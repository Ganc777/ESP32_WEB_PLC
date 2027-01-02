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
  loopR: 100,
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
  var BT_DEMO_NAMES = ['ОТКРЫТЬ', 'ЗАКРЫТЬ', 'СТОП', 'кнопка 1', 'кнопка 2', 'кнопка 3', 'кнопка 4'];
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
    REMOTE_TG:40, REMOTE_EM:41, INDICATOR:42, THERMO:43, COMMENT:44
  };
  var LG_IN = [1,1,0,2,2,1,2,2,2,1,2,2,2,1,0,0,3,0,1,0,1,1,8,0,1,2,0,2,0,1,0,1,2,1,1,4,3,3,2,3,0,0,1,0,0];
  var LG_OUT = [1,1,1,1,1,1,1,1,1,1,1,1,1,4,1,1,1,1,1,1,1,1,1,1,1,1,1,3,3,1,1,2,0,3,1,0,3,3,1,1,2,2,0,4,0];

  var SIM_DT = 40;   /* шаг mock-движка, мс (совпадает с шагом трасс 40 мс) */
  var SIM_T = 0;
  var ENG = {
    blocks: [], wires: [], running: false, demo: false,
    hist: {}, warm: false, warming: false, thermoC10: 243
  };

  function makeDemo() {
    if (window.ESP32_DEMO_LOGIC && window.ESP32_DEMO_LOGIC.blocks) {
      return JSON.parse(JSON.stringify(window.ESP32_DEMO_LOGIC));
    }
    return { blocks: [], wires: [], running: true };
  }
  function arr12(a) {
    var r = (a && a.slice) ? a.slice() : [];
    while (r.length < 12) r.push(0);
    return r;
  }
  function ensureBlocks() {
    if (!ENG.demo) {
      ENG.demo = true;
      var d = makeDemo();
      ENG.blocks = d.blocks || [];
      ENG.wires = d.wires || [];
      ENG.running = d.running !== false;
      ENG.hist = {};
      ENG.warm = false;
      ENG.warming = false;
      ENG.thermoC10 = 243;
      SIM_T = 0;
    }
    for (var i = 0; i < ENG.blocks.length; i++) {
      var b = ENG.blocks[i];
      b.out = arr12(b.out);
      b.mv = arr12(b.mv);
      b.pk = arr12(b.pk);
      if (b.type === LG.SCOPE) {
        if (!ENG.hist[i]) ENG.hist[i] = { h1: [], h2: [] };
      } else if (b.type === LG.ANALYZER) {
        if (!ENG.hist[i]) ENG.hist[i] = { h1: [], h2: [], h3: [], h4: [] };
      }
    }
    if (!ENG.warm && !ENG.warming && ENG.blocks.length) {
      ENG.warming = true;
      var warm = 200;
      for (var wi = 0; wi < ENG.blocks.length; wi++) {
        var wb = ENG.blocks[wi];
        if (wb.type === LG.SCOPE || wb.type === LG.ANALYZER) {
          var wn = Math.ceil((wb.c || 20) * 6000 / SIM_DT);
          if (wn > warm) warm = Math.min(9000, wn);
        }
      }
      for (var wk = 0; wk < warm; wk++) engStep();
      ENG.warming = false;
      ENG.warm = true;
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

  /* «Достигнут баланс»: вход в ±hysteresis/2 дольше delay и выход из ±hysteresis дольше delay. */
  function pidBalanceStep(st, diff, dead, delay) {
    var half = Math.floor((dead || 0) / 2);
    var inner = diff >= -half && diff <= half;
    var outer = diff >= -(dead || 0) && diff <= (dead || 0);
    if (!st.bal) {
      st.outTicks = 0;
      if (inner) {
        st.balTicks = (st.balTicks || 0) + SIM_DT;
        if (st.balTicks > delay) st.bal = 1;
      } else st.balTicks = 0;
    } else if (outer) {
      st.outTicks = 0;
    } else {
      st.outTicks = (st.outTicks || 0) + SIM_DT;
      if (st.outTicks > delay) { st.bal = 0; st.balTicks = 0; st.outTicks = 0; }
    }
    return !!st.bal;
  }

  function engStep() {
    SIM_T += SIM_DT;
    /* Небольшое плавное колебание температуры вокруг ~24.3 °C,
       как в текущем проекте; управляемый нагрев в демо не моделируется. */
    ENG.thermoC10 = 243 + 4 * Math.sin(SIM_T / 70000);
    for (var i = 0; i < ENG.blocks.length; i++) {
      var b = ENG.blocks[i], st = b._st || (b._st = {}), t = b.type;
      var j;
      if (b._at) {
        b._at.left -= SIM_DT;
        if (b._at.left <= 0) { b._at = null; b.at = 2; b.atFail = 0; }
      }
      switch (t) {
        case LG.CONST: b.out[0] = b.a ? 1 : 0; break;
        case LG.CONST_DEC: b.mv[0] = Math.max(0, b.a | 0); break;
        case LG.INPUT: case LG.OUTPUT: b.out[0] = dIn(i, 0); break;
        case LG.AND: case LG.OR: case LG.XOR: case LG.NAND: case LG.NOR: {
          var nIn = Math.max(2, Math.min(8, b.a | 0));
          var acc = dIn(i, 0) ? 1 : 0;
          for (j = 1; j < nIn; j++) {
            var vj = dIn(i, j) ? 1 : 0;
            if (t === LG.AND || t === LG.NAND) acc = acc && vj;
            else if (t === LG.OR || t === LG.NOR) acc = acc || vj;
            else acc = acc !== vj;
          }
          if (t === LG.NAND || t === LG.NOR) acc = !acc;
          b.out[0] = acc ? 1 : 0;
          break;
        }
        case LG.NOT: b.out[0] = dIn(i, 0) ? 0 : 1; break;
        case LG.DELAY: {
          var want = Math.max(1, Math.round((b.a || 100) / SIM_DT));
          var hist = st.hist || (st.hist = []);
          hist.push(dIn(i, 0) ? 1 : 0);
          while (hist.length > want) hist.shift();
          b.out[0] = (hist.length >= want) ? hist[0] : 0;
          break;
        }
        case LG.GENERATOR: {
          var period = Math.max(50, b.a || 1000);
          var pulse = b.b > 0 ? b.b : period / 2;
          if (pulse > period) pulse = period;
          var run = hasWire(i, 0) ? dIn(i, 0) : 1;
          if (!run) { st.phase = 0; b.out[0] = 0; break; }
          st.phase = (st.phase || 0) + SIM_DT;
          while (st.phase >= period) st.phase -= period;
          b.out[0] = (st.phase < pulse) ? 1 : 0;
          break;
        }
        case LG.SEQUENCER: {
          var nout = Math.max(1, Math.min(4, b.a | 0));
          var step = Math.max(1, b.b > 0 ? b.b : 500);
          var runS = hasWire(i, 0) ? dIn(i, 0) : 1;
          var was = st.seqRun ? 1 : 0;
          st.seqRun = runS ? 1 : 0;
          if (!runS) { st.seqPhase = 0; st.seqStep = 0; }
          else {
            if (!was) { st.seqPhase = 0; st.seqStep = 0; }
            st.seqPhase = (st.seqPhase || 0) + SIM_DT;
            while (st.seqPhase >= step) { st.seqPhase -= step; st.seqStep = ((st.seqStep || 0) + 1) % nout; }
          }
          for (j = 0; j < 4; j++) b.out[j] = 0;
          if (runS) b.out[st.seqStep || 0] = 1;
          break;
        }
        case LG.SR:
          if (dIn(i, 1)) st.q = 0; else if (dIn(i, 0)) st.q = 1;
          b.out[0] = st.q ? 1 : 0; break;
        case LG.COUNTER: {
          var nn = Math.max(1, b.a | 0);
          var val0 = dIn(i, 0), rst = dIn(i, 1);
          var cntEdge = (b.d === 1) ? edge(val0 ? 0 : 1, val0 ? 0 : 1) : edge(st.prev, val0);
          if (b.d === 1) { /* спад: считаем по переходу 1→0 */ cntEdge = (st.prev && !val0) ? 1 : 0; }
          if (rst) st.n = 0;
          else if (cntEdge) st.n = ((st.n || 0) < nn) ? ((st.n || 0) + 1) : 1;
          st.prev = val0;
          for (j = 0; j < 12; j++) { b.out[j] = 0; b.mv[j] = 0; }
          b.mv[0] = st.n || 0;
          if (nn <= 10) { if ((st.n || 0) >= 1) b.out[st.n] = 1; }
          else if ((st.n || 0) >= nn) b.out[1] = 1;
          break;
        }
        case LG.ADC_IN: {
          var v = Math.round(1650 + 900 * Math.sin(SIM_T / 2600) + (Math.random() * 6 - 3));
          b.mv[0] = Math.max(0, Math.min(3300, v)); b.out[0] = 0;
          break;
        }
        case LG.COMP: {
          var lo = b.a | 0, hi = b.b | 0;
          if (hi === 0) hi = lo;
          if (lo === 0) lo = hi;
          var mv = aIn(i, 0);
          if (lo > hi) { if (mv > lo) st.c = 1; else if (mv < hi) st.c = 0; }
          else { if (mv > hi) st.c = 0; else if (mv < lo) st.c = 1; }
          b.out[0] = st.c ? 1 : 0; b.mv[0] = mv;
          break;
        }
        case LG.ANALOG_CONST: b.mv[0] = Math.max(0, Math.min(3300, b.a | 0)); break;
        case LG.ANALOG_MATH: {
          var x = aIn(i, 0), y = aIn(i, 1), op = b.a | 0;
          var r = op === 0 ? x + y : (op === 1 ? x - y : (op === 2 ? (x * y) / 1000 : (y ? x / y * 1000 : 0)));
          b.mv[0] = Math.max(0, Math.min(10000, Math.round(r))); break;
        }
        case LG.SWITCH: {
          var sx = aIn(i, 0), sy = aIn(i, 1);
          b.mv[0] = (b.a | 0) === 1 ? Math.min(sx, sy) : Math.max(sx, sy);
          break;
        }
        case LG.SWITCH_D: b.mv[0] = dIn(i, 2) ? aIn(i, 1) : aIn(i, 0); break;
        case LG.ANALOG_OUT: {
          var fullO = (b.e >= 500) ? (b.e | 0) : 3300;
          var wantMv = Math.min(b.b | 0, fullO);
          var onO = dIn(i, 0) ? 1 : 0;
          b.out[0] = onO; b.mv[0] = onO ? wantMv : 0;
          break;
        }
        case LG.DAC8: {
          var code = 0;
          for (j = 0; j < 8; j++) if (dIn(i, j)) code |= (1 << j);
          b.mv[0] = Math.round(code * ((b.e >= 500) ? (b.e | 0) : 3300) / 255);
          b.out[0] = 0;
          break;
        }
        case LG.PID: {
          var sp = b.a | 0, dead = b.b | 0, settle = b.c > 0 ? b.c : 6;
          var kp = b.d > 0 ? b.d : 10, cool = (b.e | 0) === 1;
          var x2 = aIn(i, 0);
          var en = !hasWire(i, 1) || dIn(i, 1) !== 0;
          if (!en) {
            b.out[0] = 0; b.out[1] = 0; b.out[2] = 0; b.mv[0] = 0;
            st.integral = 0; st.balTicks = 0; st.outTicks = 0; st.bal = 0; st.errTicks = 0; st.phase = 0;
            break;
          }
          var pct = Math.max(1, Math.min(100, Math.round(Number(b.s2) || 100)));
          var pwmLimit = Math.round(10000 * pct / 100);
          var err = cool ? x2 - sp : sp - x2;
          var half = Math.floor(dead / 2), e = err;
          if (e > half) e -= half; else if (e < -half) e += half; else e = 0;
          var P = e * kp, I = 0;
          st.integral = (st.integral || 0) + e * SIM_DT * 1000;
          if (settle > 0) {
            I = st.integral * kp / (settle * 200000);
            var lim = pwmLimit * settle * 200000 / kp;
            if (st.integral > lim) st.integral = lim; else if (st.integral < -lim) st.integral = -lim;
          }
          var outP = Math.max(0, Math.min(pwmLimit, P + I));
          var delay = Math.max(1, Math.min(3600, Math.round(Number(b.s4) || 1))) * 1000;
          var bal = pidBalanceStep(st, err, dead, delay);
          if (bal) st.errTicks = 0; else st.errTicks = (st.errTicks || 0) + SIM_DT;
          var errMs = Math.max(30000, settle * 5000);
          b.out[1] = (st.errTicks > errMs) ? 1 : 0;
          b.out[2] = bal ? 1 : 0;
          b.mv[0] = Math.round(outP);
          var periodP = Math.max(1, Number(b.s1) || 10) * 1000;
          st.phase = ((st.phase || 0) + SIM_DT) % periodP;
          b.out[0] = (st.phase < outP / 10000 * periodP) ? 1 : 0;
          break;
        }
        case LG.PID_A: {
          var spA = b.a | 0, deadA = b.b | 0, settleA = b.c > 0 ? b.c : 6;
          var kpA = b.d > 0 ? b.d : 10, coolA = (b.e | 0) === 1;
          var maxOut = Math.max(1, Math.min(10000, Math.round(Number(b.s1) || 3300)));
          var xa = aIn(i, 0);
          var enA = !hasWire(i, 1) || dIn(i, 1) !== 0;
          if (!enA) {
            b.out[0] = 0; b.out[1] = 0; b.out[2] = 0; b.mv[0] = 0;
            st.integral = 0; st.balTicks = 0; st.outTicks = 0; st.bal = 0; st.errTicks = 0;
            break;
          }
          var errA = coolA ? xa - spA : spA - xa;
          var halfA = Math.floor(deadA / 2), eA = errA;
          if (eA > halfA) eA -= halfA; else if (eA < -halfA) eA += halfA; else eA = 0;
          var PA = eA * kpA, IA = 0;
          st.integral = (st.integral || 0) + eA * SIM_DT * 1000;
          if (settleA > 0) {
            IA = st.integral * kpA / (settleA * 200000);
            var limA = maxOut * settleA * 200000 / kpA;
            if (st.integral > limA) st.integral = limA; else if (st.integral < -limA) st.integral = -limA;
          }
          var outA = Math.max(0, Math.min(maxOut, PA + IA));
          var delayA = Math.max(1, Math.min(3600, Math.round(Number(b.s4) || 1))) * 1000;
          var balA = pidBalanceStep(st, errA, deadA, delayA);
          if (balA) st.errTicks = 0; else st.errTicks = (st.errTicks || 0) + SIM_DT;
          b.out[1] = (st.errTicks > Math.max(30000, settleA * 5000)) ? 1 : 0;
          b.out[2] = balA ? 1 : 0;
          b.out[0] = 0;
          b.mv[0] = Math.round(outA);
          break;
        }
        case LG.LPF: {
          var tau = Math.max(1, (b.a | 0) / 5);
          var yy = st.y === undefined ? aIn(i, 0) : st.y;
          yy = yy + (aIn(i, 0) - yy) * SIM_DT / (tau + SIM_DT);
          st.y = yy;
          b.mv[0] = Math.max(0, Math.min(10000, Math.round(yy)));
          break;
        }
        case LG.GRAPH: {
          var pts = (b.s2 || '').split(';').filter(function (s) { return s; }).map(function (s) {
            var pp = s.split(','); return { x: Number(pp[0]) || 0, y: Number(pp[1]) || 0 };
          });
          var xx = aIn(i, 0), yyy = 0, ok = false;
          for (j = 0; j < pts.length; j++) if (pts[j].x <= xx) { yyy = pts[j].y; ok = true; }
          if (!ok && pts.length) yyy = pts[0].y;
          b.mv[0] = Math.max(0, Math.round(yyy)); b.out[1] = (pts.length < 2) ? 1 : 0;
          break;
        }
        case LG.THERMO: {
          var c10 = Math.round(ENG.thermoC10);
          for (j = 0; j < 12; j++) { b.out[j] = 0; b.mv[j] = 0; }
          b.mv[0] = Math.max(0, c10 + 2732);
          b.mv[1] = Math.abs(c10);
          b.out[2] = (c10 < 0) ? 1 : 0;
          b.out[3] = 1;
          break;
        }
        case LG.INDICATOR: b.mv[0] = aIn(i, 0); break;
        case LG.EVENT: {
          var cond = (b.a | 0) === 0 || (b.a | 0) === 5 || (b.a | 0) === 10;
          if ((b.b | 0) === 1) {
            if (cond && !st.prevEv) st.evUntil = SIM_T + (b.d || 500);
            st.prevEv = cond;
            b.out[0] = (SIM_T < (st.evUntil || 0)) ? 1 : 0;
          } else b.out[0] = cond ? 1 : 0;
          break;
        }
        case LG.REMOTE: case LG.REMOTE_TG: case LG.REMOTE_EM:
          b.out[0] = st.state ? 1 : 0;
          if (t === LG.REMOTE_TG || t === LG.REMOTE_EM) b.out[1] = 1;
          break;
        case LG.SMS_IN: b.out[0] = 0; break;
        case LG.CALL_IN: b.out[0] = 0; b.out[1] = 0; break;
        case LG.SMS_OUT: case LG.TG_OUT: case LG.EML_OUT: {
          var trig = dIn(i, 0) ? 1 : 0;
          if (trig && !st.txPrev) st.txUntil = SIM_T + 500;
          st.txPrev = trig;
          b.out[0] = (SIM_T < (st.txUntil || 0)) ? 1 : 0;
          b.out[1] = 0;
          b.out[2] = 1;
          break;
        }
        default: break;
      }
      for (var p = 0; p < 12; p++) if (b.out[p]) b.pk[p] = 1;
    }
    for (var hi = 0; hi < ENG.blocks.length; hi++) {
      var hb = ENG.blocks[hi], hh = ENG.hist[hi];
      if (!hh) continue;
      if (hb.type === LG.SCOPE) {
        hh.h1.push(aIn(hi, 0)); hh.h2.push(aIn(hi, 1));
        if (hh.h1.length > 9000) { hh.h1.shift(); hh.h2.shift(); }
      } else if (hb.type === LG.ANALYZER) {
        var bits = (dIn(hi, 0) ? 1 : 0) | (dIn(hi, 1) ? 2 : 0) |
                   (dIn(hi, 2) ? 4 : 0) | (dIn(hi, 3) ? 8 : 0);
        hh.h1.push(bits & 1 ? 1 : 0); hh.h2.push(bits & 2 ? 1 : 0);
        hh.h3.push(bits & 4 ? 1 : 0); hh.h4.push(bits & 8 ? 1 : 0);
        if (hh.h1.length > 9000) { hh.h1.shift(); hh.h2.shift(); hh.h3.shift(); hh.h4.shift(); }
      }
    }
  }

  function engTick() {
    if (!ENG.running) return;
    ensureBlocks();
    if (!ENG.warm) return;
    engStep();
  }

  setInterval(engTick, SIM_DT);

  /* Пакет /api/logic/traces: история последних отсчётов (40 мс) скопов и анализаторов. */
  function buildTracePacket(fullIdx) {
    var items = [];
    var wantFull = (fullIdx !== undefined && fullIdx !== null && fullIdx >= 0);
    for (var i = 0; i < ENG.blocks.length; i++) {
      var b = ENG.blocks[i];
      if (b.type !== LG.SCOPE && b.type !== LG.ANALYZER) continue;
      if (wantFull && i !== fullIdx) continue;
      var h = ENG.hist[i] || {};
      var total = (h.h1 && h.h1.length) || 0;
      if (!total) continue;
      var samples = total;
      if (!wantFull) {
        var wn = Math.max(2, Math.ceil((b.c || 20) * 6000 / SIM_DT));
        samples = Math.min(total, wn);
      }
      items.push({ i: i, type: b.type, h: h, start: total - samples, n: samples });
    }
    var size = 4;
    for (var q = 0; q < items.length; q++) {
      size += 8 + items[q].n * (items[q].type === LG.SCOPE ? 4 : 1);
    }
    var buf = new ArrayBuffer(size), dv = new DataView(buf), off = 0;
    dv.setUint8(0, 0x54); dv.setUint8(1, 1); dv.setUint16(2, items.length, true); off = 4;
    for (var z = 0; z < items.length; z++) {
      var it = items[z];
      dv.setUint8(off, it.i); dv.setUint8(off + 1, it.type); dv.setUint8(off + 2, 1); dv.setUint8(off + 3, 0);
      dv.setUint16(off + 4, it.n, true); dv.setUint16(off + 6, 0, true); off += 8;
      if (it.type === LG.SCOPE) {
        for (var k = 0; k < it.n; k++) dv.setInt16(off + k * 2, it.h.h1[it.start + k] | 0, true);
        off += it.n * 2;
        for (var k2 = 0; k2 < it.n; k2++) dv.setInt16(off + k2 * 2, it.h.h2[it.start + k2] | 0, true);
        off += it.n * 2;
      } else {
        for (var k3 = 0; k3 < it.n; k3++) {
          dv.setUint8(off + k3, (it.h.h1[it.start + k3] ? 1 : 0) |
            (it.h.h2[it.start + k3] ? 2 : 0) | (it.h.h3[it.start + k3] ? 4 : 0) |
            (it.h.h4[it.start + k3] ? 8 : 0));
        }
        off += it.n;
      }
    }
    return buf;
  }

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
      actionNames: BT_DEMO_NAMES.slice(),
      devices: [
        { addr: 'AA:BB:CC:00:00:01', name: 'Пульт-демо 1', saved: true,
          connected: false, bonded: true, confirmed: true, encrypted: true,
          lastSeen: uptimeSec() - 30, rssi: -62, advRssi: -62, battery: -1, hasBattery: 0,
          cmds: ['01 02', '03 04', '05 06', '', '', '', ''],
          events: 0, lastEvent: 0 }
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
    if (path === '/api/logic/traces') {
      ensureBlocks();
      var mFull = /(?:^|&)full=(\d+)/.exec(u.split('?')[1] || '');
      var fullI = mFull ? Number(mFull[1]) : -1;
      var trBuf = buildTracePacket(fullI);
      return Promise.resolve({
        ok: true, status: 200,
        json: function () { return Promise.resolve({ ok: true }); },
        text: function () { return Promise.resolve(''); },
        arrayBuffer: function () { return Promise.resolve(trBuf); }
      });
    }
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
                     cmt: b.cmt || '', at: 0, atFail: 0,
                     out: [0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0], mv: [0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0], pk: [0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0] };
          });
          ENG.hist = {}; ENG.warm = false; ENG.warming = false; SIM_T = 0; ENG.thermoC10 = 243;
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
                 cmt: b.cmt || '', at: b.at || 0, atFail: b.atFail || 0,
                 out: (b.out || []).slice(), mv: (b.mv || []).slice(), pk: (b.pk || []).slice() };
      });
      /* Как в прошивке (logic_snapshot): отдали пики — сбросили их к текущим. */
      ENG.blocks.forEach(function (b) { b.pk = (b.out || []).slice(); });
      return resp({
        blocks: snap,
        wires: ENG.wires,
        running: ENG.running,
        btNames: BT_DEMO_NAMES.slice(),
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
        if (lvU.cmt !== undefined) lvD.cmt = lvU.cmt || '';
      }
      return resp({ ok: true });
    }
    if (path === '/api/logic/run') { ENG.running = true; pushEvent('логика', 'программа запущена'); return resp({ ok: true }); }
    if (path === '/api/logic/stop') { ENG.running = false; return resp({ ok: true }); }
    if (path === '/api/logic/reset') {
      /* Сброс рабочих состояний (как в прошивке): выходы, мВ и пики в ноль. */
      ensureBlocks();
      ENG.blocks.forEach(function (b) {
        b.out = [0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0]; b.mv = [0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0]; b.pk = [0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0];
        b._st = {}; b._at = null; b.at = 0; b.atFail = 0;
      });
      ENG.hist = {}; ENG.warm = false; ENG.warming = false; SIM_T = 0; ENG.thermoC10 = 243;
      return resp({ ok: true });
    }
    if (path === '/api/logic/clear') {
      ENG.blocks = []; ENG.wires = []; ENG.running = false; ENG.demo = true;
      ENG.hist = {}; ENG.warm = false; ENG.warming = false; SIM_T = 0;
      return resp({ ok: true });
    }
    if (path === '/api/logic/autotune') {
      ensureBlocks();
      if (method !== 'POST' || !body) return resp({ ok: true });
      var atId = Number(body.block);
      if (!(atId >= 0 && atId < ENG.blocks.length)) return fail('неверный блок');
      var atB = ENG.blocks[atId];
      if (atB.type !== LG.PID && atB.type !== LG.PID_A) return fail('автоподбор только для ПИ');
      if (body.cancel) { atB._at = null; atB.at = 0; atB.atFail = 0; }
      else { atB._at = { left: 1600 }; atB.at = 1; atB.atFail = 0; }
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
    return resp({ loopR: SETTINGS.loopR || 100, min: 5, max: 200, def: 100 });
  }
  if (path === '/api/settings/reset') { SETTINGS = (function () { return JSON.parse(JSON.stringify(SETTINGS)); })(); SETTINGS.loopR = 100; pushEvent('настройки', 'заводской сброс (демо)'); return resp({ ok: true }); }
    if (path === '/api/reboot') { pushEvent('система', 'перезагрузка (демо)'); return resp({ ok: true }); }
    if (path === '/api/power/off') { pushEvent('система', 'выключение (демо)'); return resp({ ok: true }); }
    if (path === '/api/time/sync') { pushEvent('время', 'запрошена синхронизация NTP (демо)'); return resp({ ok: true }); }
    if (path === '/api/time/http') return fail('в демо HTTP-время недоступно');

    /* БЛЮТУС */
    if (path === '/api/bt/devices') return resp(buildDevices());
    if (path === '/api/bt/candidates') return resp({ devices: [] });
    if (path === '/api/bt/last') return resp({ at: 0, action: -1, addr: '' });
    if (path === '/api/bt/seen') return resp({ devices: [] });
    if (path === '/api/bt/scan') return resp({ ok: true });
    if (path === '/api/bt/pair') return resp({ ok: true });
    if (path === '/api/bt/connect') return resp({ ok: true });
    if (path === '/api/bt/delete') return resp({ ok: true });
    if (path === '/api/bt/save') {
      if (method === 'POST' && opts && opts.body) {
        try {
          var bp = new URLSearchParams(String(opts.body));
          for (var bi = 1; bi <= 4; bi++) {
            var bn = bp.get('n' + bi);
            if (bn && bn.trim()) BT_DEMO_NAMES[2 + bi] = bn.trim();
          }
          pushEvent('action', 'пользовательские имена кнопок сохранены (демо)');
        } catch (e) {}
      }
      return resp({ ok: true });
    }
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

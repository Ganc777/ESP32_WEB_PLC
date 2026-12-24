// Имитация API прошивки для офлайн-отрисовки страницы панели.
// Структуры должны совпадать с docs/API-MODEM.md, main/telemetry_json.c, main/web_server.c.
const http = require('http');
const fs = require('fs');
const path = require('path');

const root = path.resolve(__dirname, '..');
const htmlPath = path.join(root, 'main', 'web_app.html');
if (!fs.existsSync(htmlPath)) {
  console.error('main/web_app.html is missing: run tools\\build-web.ps1 -KeepUncompressed first');
  process.exit(2);
}
const html = fs.readFileSync(htmlPath, 'utf8');

let tick = 0;
let btEnabled = true;
const start = Date.now();
let events = [];
let nextId = 1;

function status() {
  tick++;
  const uptime = Math.floor((Date.now() - start) / 1000) + 3600;
  const load = 18 + 12 * Math.sin(tick / 6);
  const psramTotal = 8388608;
  const psramFree = psramTotal - 220000 - (tick % 50) * 1000;
  return {
    ts: uptime, type: 'status', uptime, boots: 3, reset: 1,
    cpu: { cores: 2, mhz: 240, load: Math.max(1, load), core: [Math.max(1, load + 4), Math.max(0, load - 5)] },
    mem: {
      total: 400000, free: 210000, minFree: 180500, used: 190000, usedPct: 47.5, frag: 6.2,
      inner: { total: 400000, free: 210000, largest: 120000 },
      psram: { total: psramTotal, free: psramFree, largest: 8000000 }
    },
    // У ESP32 нет встроенного датчика температуры: настоящая плата возвращает valid=0.
    temp: { cpu: 0, valid: 0 },
    // Делитель напряжения батареи T-Call на GPIO35 (настоящий /api/status содержит mv/pct).
    power: { source: 'battery', valid: 1, voltage: 3.98, mv: 3980, pct: 76, current: 0, power: 0 },
    wifi: { connected: 1, ssid: 'Demo-WiFi', ip: '192.168.1.153', rssi: -52 + Math.round(4 * Math.sin(tick / 5)), channel: 6, noise: -96 },
    bt: { state: 3, links: 1, subs: 0 },
    tasks: { total: 12, running: 2 },
    flash: { size: 4194304, version: '1.0.0', idf: 'v5.5.1' }
  };
}

const devices = () => ([
  { addr: 'D4:1C:AA:00:11:22', name: 'Датчик гостиной', advName: 'TH-Guest', connected: true, bonded: true, rssi: -61, advRssi: -61, battery: 78, hasBattery: 1, button: 'Кнопка A', command: 'LED ON', events: 4, services: 3 },
  { addr: 'F2:9B:44:8C:10:07', name: 'F2:9B:44:8C:10:07', advName: 'Mi Band 8', connected: false, bonded: false, rssi: -74, advRssi: -74, battery: -1, hasBattery: 0, button: '', command: '', events: 0, services: 0 }
]);

function pushEvent() {
  const kinds = ['button', 'button', 'battery', 'disconnect', 'connect'];
  const kind = kinds[Math.floor(Math.random() * kinds.length)];
  const ev = {
    id: nextId++,
    kind,
    device: kind === 'disconnect' ? 'Ми Браслет' : 'Датчик гостиной',
    source: 'BLE',
    message: kind === 'button' ? 'LED ON' : kind === 'battery' ? 'battery low: 18%' : 'device connected',
    value: kind === 'battery' ? 18 : -1,
    uptime: Math.floor((Date.now() - start) / 1000) + 3600
  };
  events.unshift(ev);
  events = events.slice(0, 16);
  return ev;
}

/* ======================= Имитация SIM800L ======================= */
// MODEM_STATE=nosim|off принудительно задаёт состояние баннера для скриншотов; без него
// имитация ведёт себя как исправная плата. POST-действия по-прежнему меняют текущее состояние.
const envMode = String(process.env.MODEM_STATE || '').toLowerCase();
const forcedMode = (envMode === 'nosim' || envMode === 'off') ? envMode : '';

let simReady = forcedMode === 'nosim' ? 0 : 1;
let powered = forcedMode === 'off' ? 0 : 1;
let state = forcedMode === 'off' ? 0 : (forcedMode === 'nosim' ? 4 : 3);
let stateText = forcedMode === 'off' ? 'выключен' : (forcedMode === 'nosim' ? 'нет SIM' : 'готов');
let busyUntil = 0;
let bigTick = 0;

const apnStore = {
  apn: 'internet.mts.ru', user: '', pass: '',
  factory: { apn: '', user: '', pass: '' }
};

let smsItems = [
  { index: 1, status: 'REC UNREAD', from: '+79001234567', ts: '24/12/02,15:03:11', text: 'Проверка связи' },
  { index: 2, status: 'REC READ', from: '+79161234567', ts: '24/12/02,15:01:02', text: 'Баланс: 245.30 руб.\nТариф «Smart» активен до 31.12.2026' },
  { index: 3, status: 'REC READ', from: 'MTS', ts: '24/12/01,09:41:55', text: 'Ваш номер 8 (900) 123-45-67. Бонусы: 34.00. Подробнее *100#' }
];
let smsSeq = 4;
let smsState = 2;
let smsStateText = 'загружено';
let smsStateTimer = null;

let ussd = { state: 0, stateText: '—', text: '', ts: 0 };
let call = { state: 0, stateText: 'нет вызова', number: '', since: 0, minutes: 0 };
let httpResult = { state: 0, stateText: 'не выполнялся', code: 0, bytes: 0, url: '', body: '' };
let gprsStore = {
  apn: 'internet.mts.ru', user: '', pass: '',
  attached: 1, ip: '10.12.34.56', connected: 1, state: 2, stateText: 'подключено'
};
const counters = { cmds: 120, errors: 2, timeouts: 1, restarts: 0 };

const AT_LOG_MAX = 64;
let log = [];
let logSeq = 0;

const uptime = () => Math.floor((Date.now() - start) / 1000) + 3600;
const pad2 = (n) => (n < 10 ? '0' : '') + n;

function logPush(d, s) {
  log.push({ t: uptime(), d, s });
  if (log.length > AT_LOG_MAX) log.shift();
  logSeq++;
  if (d === 'tx') counters.cmds++;
}

function seedLog() {
  const lines = [
    ['tx', 'AT'], ['rx', 'OK'],
    ['tx', 'ATE0'], ['rx', 'OK'],
    ['tx', 'AT+CPIN?'], ['rx', '+CPIN: READY'], ['rx', 'OK'],
    ['tx', 'AT+CSQ'], ['rx', '+CSQ: 18,0'], ['rx', 'OK'],
    ['tx', 'AT+CREG?'], ['rx', '+CREG: 0,1'], ['rx', 'OK'],
    ['tx', 'AT+COPS?'], ['rx', '+COPS: 0,0,"MTS RUS"'], ['rx', 'OK'],
    ['tx', 'AT+CGATT?'], ['rx', '+CGATT: 1'], ['rx', 'OK'],
    ['tx', 'AT+CIFSR'], ['rx', '10.12.34.56'], ['rx', 'OK'],
    ['tx', 'AT+CMGL="ALL"'], ['rx', '+CMGL: 1,"REC UNREAD","+79001234567",,"24/12/02,15:03:11"'], ['rx', 'Проверка связи'], ['rx', 'OK']
  ];
  for (const [d, s] of lines) logPush(d, s);
}
seedLog();

function syncState() {
  if (!powered) {
    state = 0; stateText = 'выключен';
  } else if (!simReady) {
    state = 4; stateText = 'нет SIM';
  } else {
    state = 3; stateText = 'готов';
  }
}

function signal() {
  const csq = 15 + ((bigTick * 3 + 2) % 6);   // 15..20, как у живой сети
  return { csq, dbm: -113 + 2 * csq };
}

function barsFor(csq) {
  if (csq === 99 || !csq) return 0;
  if (csq >= 20) return 5;
  if (csq >= 15) return 4;
  if (csq >= 10) return 3;
  if (csq >= 5) return 2;
  return 1;
}

function setSmsState(s, t, ms) {
  smsState = s;
  smsStateText = t;
  if (smsStateTimer) clearTimeout(smsStateTimer);
  smsStateTimer = null;
  if (ms) {
    smsStateTimer = setTimeout(() => { smsState = 2; smsStateText = 'загружено'; }, ms);
  }
}

function smsStamp() {
  const d = new Date();
  return pad2(d.getFullYear() % 100) + '/' + pad2(d.getMonth() + 1) + '/' + pad2(d.getDate()) +
    ',' + pad2(d.getHours()) + ':' + pad2(d.getMinutes()) + ':' + pad2(d.getSeconds());
}

function disconnectGprs() {
  gprsStore.attached = 0;
  gprsStore.ip = '';
  gprsStore.connected = 0;
  gprsStore.state = 0;
  gprsStore.stateText = 'не подключено';
}

function modemJson(mode) {
  const effPowered = mode === 'off' ? 0 : powered;
  const effSim = effPowered && mode !== 'nosim' ? simReady : 0;
  const st = mode === 'off' ? 0 : (mode === 'nosim' ? 4 : state);
  const txt = mode === 'off' ? 'выключен' : (mode === 'nosim' ? 'нет SIM' : stateText);
  const hasNet = st === 3;
  const sig = hasNet ? signal() : { csq: 99, dbm: 0 };
  const batMv = 3978 + (bigTick % 6);
  const batPct = Math.round((batMv - 3300) * 100 / 900);
  const smsVisible = hasNet;

  return {
    ts: uptime(),
    state: st,
    stateText: txt,
    busy: Date.now() < busyUntil ? 1 : 0,
    powered: effPowered,
    poweredAt: 12000,
    pins: { power: 23, pwrkey: 4, rst: 5, tx: 26, rx: 27, bat: 35 },
    uart: { baud: 115200, rxIdle: 1 },
    ip5306: { present: 1, level: 3 },
    hw: effPowered ? { model: 'SIM800 R14.18', fw: 'Revision:1418B05SIM800L24', imei: '860000000000000' } :
      { model: '—', fw: '—', imei: '—' },
    sim: !effPowered ?
      { ready: 0, pin: '—', iccid: '', imsi: '' } :
      (effSim ? { ready: 1, pin: 'READY', iccid: '89701000000000000000', imsi: '250010000000000' } :
        { ready: 0, pin: 'NO SIM', iccid: '', imsi: '' }),
    net: {
      csq: sig.csq, ber: sig.csq === 99 ? 99 : 0, dbm: sig.dbm, bars: barsFor(sig.csq),
      reg: hasNet ? 1 : 0,
      regText: hasNet ? 'домашняя сеть' : (st === 4 ? 'нет SIM' : (st === 0 ? 'модем выключен' : 'не зарегистрирован')),
      lac: hasNet ? '0x1A2B' : '0x0000',
      cid: hasNet ? '0x1234' : '0x0000',
      gprs: hasNet ? 1 : 0,
      operator: hasNet ? 'MTS RUS' : '',
      roaming: 0,
      tech: hasNet ? '2G' : '—'
    },
    gprs: hasNet ? {
      apn: gprsStore.apn, user: gprsStore.user, attached: gprsStore.attached,
      ip: gprsStore.ip, connected: gprsStore.connected,
      state: gprsStore.state, stateText: gprsStore.stateText
    } : {
      apn: apnStore.apn, user: apnStore.user, attached: 0, ip: '',
      connected: 0, state: 0, stateText: 'не подключено'
    },
    sms: {
      used: smsVisible ? smsItems.length : 0,
      total: 20,
      unread: smsVisible ? smsItems.filter((i) => /UNREAD/.test(i.status)).length : 0,
      state: smsVisible ? smsState : 0,
      stateText: smsVisible ? smsStateText : 'не загружено',
      items: smsVisible ? smsItems.map((i) => ({ ...i })) : []
    },
    call: { ...call },
    ussd: { ...ussd },
    http: { ...httpResult },
    bat: { mv: batMv, pct: batPct, valid: 1 },
    at: {
      cmd: 'AT+CSQ', resp: '+CSQ: ' + sig.csq + ',0',
      ok: sig.csq === 99 ? 0 : 1, ms: 34 + (bigTick % 18)
    },
    log: log.slice(),
    logSeq,
    counters: { ...counters }
  };
}

// Живые изменения: раз в 2 секунды модем отвечает на AT+CSQ, батарея и CSQ
// слегка гуляют, чтобы страница на глазах обновлялась.
setInterval(() => {
  bigTick++;
  if (powered && simReady && state === 3) {
    const s = signal();
    logPush('tx', 'AT+CSQ');
    logPush('rx', '+CSQ: ' + s.csq + ',0');
    logPush('rx', 'OK');
  }
}, 2000);

function readBody(req) {
  return new Promise((resolve) => {
    let d = '';
    req.setEncoding('utf8');
    req.on('data', (c) => { d += c; if (d.length > 1000000) d = d.slice(0, 1000000); });
    req.on('end', () => resolve(d));
  });
}

const server = http.createServer(async (req, res) => {
  const u = new URL(req.url, 'http://x');
  const json = (o) => { res.writeHead(200, { 'Content-Type': 'application/json' }); res.end(JSON.stringify(o)); };

  if (u.pathname === '/' || u.pathname === '/index.html') {
    res.writeHead(200, { 'Content-Type': 'text/html; charset=utf-8' });
    return res.end(html);
  }
  if (u.pathname === '/api/status') {
    const since = Number(u.searchParams.get('since') || 0);
    const st = status();
    st.events = events.filter((e) => e.id > since);
    return json(st);
  }
  if (u.pathname === '/api/wifi') {
    return json({ connected: 1, state: 2, ssid: 'Demo-WiFi', ip: '192.168.1.153', gw: '192.168.1.1', mask: '255.255.255.0', mac: 'A0:B1:C2:D3:E4:F5', bssid: '11:22:33:44:55:66', rssi: -52, channel: 6, noise: -96, staticIp: 1, connects: 2, disconnects: 1 });
  }
  if (u.pathname === '/api/bt/devices') {
    return json({ scanning: false, enabled: btEnabled ? 1 : 0, state: 3, addr: 'A0:B1:C2:D3:E4:F6', name: 'TCALL-A0B1C2', links: 1, subs: 0, txPower: 3, devices: devices() });
  }
  if (u.pathname === '/api/bt/press') {
    pushEvent();
    return json({ ok: true });
  }

  /* APN из NVS */
  if (u.pathname === '/api/settings/apn') {
    if (req.method === 'POST') {
      const raw = await readBody(req);
      let data = {};
      try { data = JSON.parse(raw || '{}'); } catch (e) { data = {}; }
      apnStore.apn = String(data.apn || '').slice(0, 64);
      apnStore.user = String(data.user || '').slice(0, 32);
      apnStore.pass = String(data.pass || '').slice(0, 32);
      gprsStore.apn = apnStore.apn || gprsStore.apn;
      return json({ ok: 1 });
    }
    return json({ apn: apnStore.apn, user: apnStore.user, pass: apnStore.pass, factory: apnStore.factory });
  }

  /* GET /api/modem — единственный источник данных страницы */
  if (u.pathname === '/api/modem') {
    const q = String(u.searchParams.get('modem') || '').toLowerCase();
    return json(modemJson(q === 'nosim' || q === 'off' ? q : forcedMode));
  }

  /* Действия модема: ставят задачу и сразу отвечают, как прошивка. */
  if (u.pathname.indexOf('/api/modem/') === 0) {
    const action = u.pathname.slice('/api/modem/'.length);
    busyUntil = Date.now() + 900;

    if (action === 'power') {
      const on = Number(u.searchParams.get('on'));
      if (on === 0) {
        powered = 0;
        syncState();
        disconnectGprs();
        call = { state: 0, stateText: 'нет вызова', number: '', since: 0, minutes: 0 };
        logPush('tx', 'AT+CPOWD=1');
        logPush('rx', 'NORMAL POWER DOWN');
      } else {
        if (on === 2) counters.restarts++;
        powered = 1;
        simReady = 1;
        syncState();
        disconnectGprs();
        logPush('tx', on === 2 ? 'AT+CFUN=1,1' : 'AT+CFUN=1');
        logPush('rx', 'OK');
        logPush('tx', 'AT+CPIN?');
        logPush('rx', '+CPIN: READY');
      }
      return json({ ok: 1, queued: 1 });
    }

    if (action === 'reset') {
      logPush('tx', 'AT+RST');
      logPush('rx', 'OK');
      return json({ ok: 1, queued: 1 });
    }

    if (action === 'refresh') {
      logPush('tx', 'AT');
      logPush('rx', 'OK');
      logPush('tx', 'AT+CSQ');
      logPush('rx', '+CSQ: ' + signal().csq + ',0');
      return json({ ok: 1, queued: 1 });
    }

    if (action === 'sms/refresh') {
      setSmsState(2, 'загружено');
      logPush('tx', 'AT+CMGL="ALL"');
      logPush('rx', '+CMGL: ' + smsItems.length + ' сообщений');
      logPush('rx', 'OK');
      return json({ ok: 1, queued: 1 });
    }

    if (action === 'sms/send') {
      const raw = await readBody(req);
      let data = {};
      if (raw) { try { data = JSON.parse(raw); } catch (e) { data = {}; } }
      const to = String(data.to || u.searchParams.get('to') || '').trim();
      const text = String(data.text !== undefined ? data.text : (u.searchParams.get('text') || ''));
      if (!to || !text) return json({ ok: 0, error: 'нужен номер и текст SMS' });
      smsItems.push({
        index: smsSeq++, status: 'STO SENT', from: to, ts: smsStamp(), text
      });
      setSmsState(5, 'отправлено', 4000);
      logPush('tx', 'AT+CMGS="' + to + '"');
      logPush('rx', '> ' + text.slice(0, 40));
      logPush('rx', '+CMGS: ' + (10 + smsSeq));
      return json({ ok: 1, queued: 1 });
    }

    if (action === 'sms/read') {
      const index = Number(u.searchParams.get('index') || 0);
      const item = smsItems.find((i) => Number(i.index) === index);
      if (item) item.status = 'REC READ';
      setSmsState(2, 'загружено');
      logPush('tx', 'AT+CMGR=' + index);
      logPush('rx', item ? (item.ts + ' ' + item.from) : 'ERROR');
      return json({ ok: 1, queued: 1 });
    }

    if (action === 'sms/delete') {
      const index = Number(u.searchParams.get('index') || 0);
      if (index === 0) smsItems = [];
      else smsItems = smsItems.filter((i) => Number(i.index) !== index);
      setSmsState(2, 'загружено');
      logPush('tx', 'AT+CMGD=' + index);
      logPush('rx', 'OK');
      return json({ ok: 1, queued: 1 });
    }

    if (action === 'call') {
      const act = String(u.searchParams.get('action') || '');
      const number = String(u.searchParams.get('number') || '');
      if (act === 'dial') {
        call = { state: 1, stateText: 'исходящий набор', number, since: uptime(), minutes: 0 };
        logPush('tx', 'ATD' + number + ';');
        logPush('rx', 'OK');
      } else if (act === 'answer') {
        call = { state: 3, stateText: 'разговор', number: call.number || '+79001234567', since: uptime(), minutes: 0 };
        logPush('tx', 'ATA');
        logPush('rx', 'OK');
      } else {
        call = { state: 0, stateText: 'нет вызова', number: '', since: 0, minutes: 0 };
        logPush('tx', 'ATH');
        logPush('rx', 'OK');
      }
      return json({ ok: 1, queued: 1 });
    }

    if (action === 'ussd') {
      const code = String(u.searchParams.get('code') || '');
      let text;
      if (code.indexOf('100') >= 0) {
        text = 'Баланс: 245.30 руб.\nБонусы: 34.00\nТариф «Smart» действует до 31.12.2026';
      } else if (code.indexOf('101') >= 0) {
        text = 'Остаток пакета: 4.2 ГБ\nМинуты: 120\nSMS: 48';
      } else {
        text = 'Ответ сети на запрос ' + code + '\nЗапрос выполнен успешно.';
      }
      ussd = { state: 2, stateText: 'ответ получен', text, ts: uptime() };
      logPush('tx', 'AT+CUSD=1,"' + code + '"');
      logPush('rx', '+CUSD: 0,"' + text.replace(/\n/g, ' / ') + '"');
      return json({ ok: 1, queued: 1 });
    }

    if (action === 'gprs') {
      const act = String(u.searchParams.get('action') || '');
      if (act === 'up') {
        gprsStore.apn = String(u.searchParams.get('apn') || '') || apnStore.apn || 'internet.mts.ru';
        gprsStore.user = String(u.searchParams.get('user') || '');
        gprsStore.pass = String(u.searchParams.get('pass') || '');
        gprsStore.attached = 1;
        gprsStore.ip = '10.12.34.56';
        gprsStore.connected = 1;
        gprsStore.state = 2;
        gprsStore.stateText = 'подключено';
        logPush('tx', 'AT+CSTT="' + gprsStore.apn + '"');
        logPush('rx', 'OK');
        logPush('tx', 'AT+CIICR');
        logPush('rx', 'OK');
        logPush('tx', 'AT+CIFSR');
        logPush('rx', gprsStore.ip);
      } else {
        disconnectGprs();
        logPush('tx', 'AT+CIPSHUT');
        logPush('rx', 'SHUT OK');
      }
      return json({ ok: 1, queued: 1 });
    }

    if (action === 'http') {
      const url = String(u.searchParams.get('url') || '');
      const method = String(u.searchParams.get('method') || 'GET').toUpperCase();
      const body = String(u.searchParams.get('body') || '');
      if (!url) {
        httpResult = { state: 3, stateText: 'ошибка: пустой URL', code: 0, bytes: 0, url: '', body: '' };
        return json({ ok: 1, queued: 1 });
      }
      const payload = {
        ok: true,
        method,
        url,
        via: 'SIM800L',
        operator: 'MTS RUS',
        html: '<b>MTS</b> & OK',
        echo: body
      };
      const text = JSON.stringify(payload, null, 2);
      httpResult = {
        state: 2, stateText: 'готово', code: 200,
        bytes: Buffer.byteLength(text, 'utf8'), url, body: text
      };
      logPush('tx', 'AT+HTTPINIT');
      logPush('rx', 'OK');
      logPush('tx', 'AT+HTTPACTION=' + (method === 'POST' ? 1 : 0));
      logPush('rx', '+HTTPACTION: ' + (method === 'POST' ? 1 : 0) + ',200,' + httpResult.bytes);
      return json({ ok: 1, queued: 1 });
    }

    return json({ ok: 1, queued: 1 });
  }

  if (u.pathname === '/assets/pinout-v2.jpg') {
    const f = fs.readFileSync(path.join(root, 'web', 'pinout.jpg'));
    res.writeHead(200, { 'Content-Type': 'image/jpeg' }); return res.end(f);
  }
  if (u.pathname === '/api/gpio') {
    return json({ pins: gpioPins() });
  }
  if (u.pathname.indexOf('/api/gpio/') === 0) {
    const pin = Number(u.searchParams.get('pin') || 0);
    const p = gpioState[pin];
    if (!p) { res.writeHead(400); return res.end('no pin'); }
    if (u.pathname === '/api/gpio/set') {
      p.mode = 1; p.level = Number(u.searchParams.get('level') || 0) ? 1 : 0;
    } else if (u.pathname === '/api/gpio/pulse') {
      p.mode = 1; p.level = 0;
      setTimeout(() => { p.level = 1; }, 1200);
    } else if (u.pathname === '/api/gpio/in') {
      p.mode = 0; p.level = 0;
    }
    return json({ ok: true });
  }  if (u.pathname === '/api/time') {
    const up = uptime();
    return json({
      valid: 1, synced: 1, enabled: 1, server: 'pool.ntp.org', tz: 180,
      year: 2026, month: 12, day: 2, hms: 75600, local: '21:00:00',
      lastSync: Math.max(0, up - 120), nextSync: up + 3480
    });
  }
  if (u.pathname === '/api/events') {
    return json({ events: events.slice(0, 50), total: events.length });
  }
  if (u.pathname === '/api/bt/enable') { btEnabled = String(u.searchParams.get('on') || '1') !== '0'; return json({ ok: true }); }
  if (u.pathname.indexOf('/api/bt/') === 0) return json({ ok: true });
  res.writeHead(404); res.end('nope');
});

const port = Number(process.env.PORT || 8099);
server.listen(port, () => console.log('mock on ' + port + (forcedMode ? ' (modem=' + forcedMode + ')' : '')));

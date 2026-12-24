// Небольшой драйвер Chrome DevTools Protocol поверх самодельного клиента WebSocket.
// Использование: node cdp-check.js <url> <out.png|-> <expr> [width] [height] [waitMs]
const { spawn } = require('child_process');
const http = require('http');
const fs = require('fs');
const os = require('os');
const path = require('path');

const CHROME = process.env.CHROME || 'C:\\Program Files\\Google\\Chrome\\Application\\chrome.exe';
const url = process.argv[2];
const outPng = process.argv[3] && process.argv[3] !== '-' ? process.argv[3] : null;
const expr = process.argv[4] || '1';
const width = Number(process.argv[5] || 1440);
const height = Number(process.argv[6] || 1200);
const waitMs = Number(process.argv[7] || 4000);

const port = 9400 + Math.floor(Math.random() * 400);
const userDir = fs.mkdtempSync(path.join(os.tmpdir(), 'cdp-'));
const chrome = spawn(CHROME, ['--headless=new', '--disable-gpu', '--no-sandbox', '--hide-scrollbars',
  '--remote-debugging-port=' + port, '--user-data-dir=' + userDir,
  '--window-size=' + width + ',' + height, 'about:blank'], { stdio: 'ignore' });

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const getJSON = (p) => new Promise((resolve, reject) => {
  http.get({ host: '127.0.0.1', port, path: p }, (res) => {
    let d = '';
    res.on('data', (c) => (d += c));
    res.on('end', () => { try { resolve(JSON.parse(d)); } catch (e) { reject(e); } });
  }).on('error', reject);
});

async function devtools() {
  for (let i = 0; i < 120; i++) {
    try { return await getJSON('/json/version'); } catch (e) { await sleep(100); }
  }
  throw new Error('devtools unavailable');
}

function wsConnect(wsUrl) {
  return new Promise((resolve, reject) => {
    const u = new URL(wsUrl);
    const req = http.request({
      host: u.hostname, port: u.port, path: u.pathname + u.search, headers: {
        Connection: 'Upgrade', Upgrade: 'websocket',
        'Sec-WebSocket-Version': '13',
        'Sec-WebSocket-Key': Buffer.from(Math.random().toString()).toString('base64')
      }
    });
    req.on('upgrade', (res, socket) => {
      socket.setNoDelay(true);
      resolve(socket);
    });
    req.on('error', reject);
    req.end();
  });
}

// Кодирует один клиентский кадр (с маской, как требует спецификация).
function frame(text) {
  const payload = Buffer.from(text, 'utf8');
  const mask = Buffer.from([1, 2, 3, 4]);
  let header;
  if (payload.length < 126) {
    header = Buffer.alloc(2);
    header[1] = 0x80 | payload.length;
  } else if (payload.length < 65536) {
    header = Buffer.alloc(4);
    header[1] = 0x80 | 126;
    header.writeUInt16BE(payload.length, 2);
  } else {
    header = Buffer.alloc(10);
    header[1] = 0x80 | 127;
    header.writeBigUInt64BE(BigInt(payload.length), 2);
  }
  header[0] = 0x81;
  const masked = Buffer.alloc(payload.length);
  for (let i = 0; i < payload.length; i++) masked[i] = payload[i] ^ mask[i % 4];
  return Buffer.concat([header, mask, masked]);
}

(async () => {
  await devtools();
  const page = (await getJSON('/json/list')).find((t) => t.type === 'page');
  const socket = await wsConnect(page.webSocketDebuggerUrl);

  const pending = new Map();
  const events = [];
  let buf = Buffer.alloc(0);
  let nextId = 0;

  socket.on('data', (chunk) => {
    buf = Buffer.concat([buf, chunk]);
    for (;;) {
      if (buf.length < 2) return;
      const op = buf[0] & 0x0f;
      const masked = (buf[1] & 0x80) !== 0;
      let len = buf[1] & 0x7f;
      let off = 2;
      if (len === 126) { if (buf.length < 4) return; len = buf.readUInt16BE(2); off = 4; }
      else if (len === 127) { if (buf.length < 10) return; len = Number(buf.readBigUInt64BE(2)); off = 10; }
      if (masked) off += 4;
      if (buf.length < off + len) return;
      const payload = buf.subarray(off, off + len).toString('utf8');
      buf = buf.subarray(off + len);
      if (op === 8) { socket.end(); return; }
      if (op !== 1) continue;
      const msg = JSON.parse(payload);
      if (msg.id !== undefined && pending.has(msg.id)) {
        pending.get(msg.id)(msg);
        pending.delete(msg.id);
      } else if (msg.method) {
        events.push(msg);
      }
    }
  });

  const send = (method, params) => new Promise((resolve) => {
    const id = ++nextId;
    pending.set(id, resolve);
    socket.write(frame(JSON.stringify({ id, method, params: params || {} })));
  });

  await send('Runtime.enable');
  await send('Log.enable');
  await send('Page.enable');
  await send('Emulation.setDeviceMetricsOverride', { width, height, deviceScaleFactor: 1, mobile: false });
  await send('Page.navigate', { url });
  await sleep(waitMs);

  const logs = [];
  for (const ev of events) {
    if (ev.method === 'Runtime.consoleAPICalled') {
      logs.push({ kind: ev.params.type, text: (ev.params.args || []).map((a) => a.value !== undefined ? String(a.value) : a.description).join(' ') });
    } else if (ev.method === 'Runtime.exceptionThrown') {
      const d = ev.params.exceptionDetails || {};
      logs.push({ kind: 'EXCEPTION', text: (d.exception && (d.exception.description || d.exception.value)) || d.text });
    } else if (ev.method === 'Log.entryAdded') {
      logs.push({ kind: 'log-' + ev.params.entry.level, text: ev.params.entry.text + ' @' + (ev.params.entry.url || '') });
    }
  }

  const evalRes = await send('Runtime.evaluate', { expression: expr, returnByValue: true, awaitPromise: true });
  let value = null;
  if (evalRes.result) {
    if (evalRes.result.exceptionDetails) value = 'EXPR_ERROR: ' + JSON.stringify(evalRes.result.exceptionDetails.exception && evalRes.result.exceptionDetails.exception.description);
    else value = evalRes.result.result.value;
  }

  if (outPng) {
    const shot = await send('Page.captureScreenshot', { format: 'png', captureBeyondViewport: true });
    if (shot.result && shot.result.data) fs.writeFileSync(outPng, Buffer.from(shot.result.data, 'base64'));
  }

  console.log(JSON.stringify({ logs, value }, null, 2));
  try { socket.end(); } catch (e) {}
  chrome.kill();
  process.exit(0);
})().catch((e) => {
  console.error('driver failed: ' + e.message);
  try { chrome.kill(); } catch (x) {}
  process.exit(1);
});

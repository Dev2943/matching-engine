#!/usr/bin/env node
// venue_bridge.js — the venue process on a WebSocket.
//
// The stream bridge in bridge.js is one-way: telemetry out, nothing in. A
// trading terminal has to send orders, so this one is bidirectional.
//
//   venue stdout  ──▶  JSON frames  ──▶  every connected client
//   client         ──▶  order/cancel/sim commands ──▶ venue stdin
//
// Two properties carried over deliberately from bridge.js:
//
//   The venue's stdout is drained whether or not anyone is watching. If it
//   weren't, the pipe buffer would fill and the venue would block on write --
//   a background browser tab could stall the matching engine.
//
//   A client whose socket is backing up gets its frame dropped rather than
//   queued. Market data that arrives late is worthless, and an unbounded queue
//   is how a slow tab becomes a memory leak.
//
// Requires: npm install ws

const http = require('http');
const fs = require('fs');
const path = require('path');
const readline = require('readline');
const { spawn } = require('child_process');

let WebSocketServer;
try {
  ({ WebSocketServer } = require('ws'));
} catch {
  console.error('Missing dependency "ws".\n\n  cd web && npm install ws\n');
  process.exit(1);
}

const PORT  = Number(process.env.PORT || 8081);
const ROOT  = path.resolve(__dirname, '..');
const VENUE = process.env.VENUE || path.join(ROOT, 'build', 'venue');

const VENUE_ARGS = [
  '--rate',         process.env.RATE         || '5000',
  '--participants', process.env.PARTICIPANTS || '6',
  '--fps',          process.env.FPS          || '20',
  '--mid',          process.env.MID          || '32768',
];

if (!fs.existsSync(VENUE)) {
  console.error(`No venue binary at ${VENUE}\nRun: make`);
  process.exit(1);
}

const venue = spawn(VENUE, VENUE_ARGS, { stdio: ['pipe', 'pipe', 'inherit'] });
venue.on('error', (e) => { console.error(`Could not start venue: ${e.message}`); process.exit(1); });
venue.on('exit', (c, s) => { console.error(`Venue exited (code ${c}, signal ${s})`); process.exit(1); });

let latest = null, frames = 0, dropped = 0, commands = 0, rejected = 0;

const server = http.createServer((req, res) => {
  const url = (req.url || '/').split('?')[0];
  if (url === '/health') {
    res.writeHead(200, { 'Content-Type': 'application/json' });
    res.end(JSON.stringify({ venue: VENUE, args: VENUE_ARGS,
                             clients: wss.clients.size, frames, dropped,
                             commands, rejected }));
    return;
  }
  const file = url === '/' ? 'terminal.html' : url.replace(/^\//, '');
  const full = path.join(__dirname, path.normalize(file).replace(/^(\.\.[/\\])+/, ''));
  fs.readFile(full, (err, buf) => {
    if (err) { res.writeHead(404); res.end('Not found'); return; }
    const type = full.endsWith('.html') ? 'text/html'
               : full.endsWith('.js')   ? 'text/javascript'
               : full.endsWith('.css')  ? 'text/css' : 'application/octet-stream';
    res.writeHead(200, { 'Content-Type': type });
    res.end(buf);
  });
});

const wss = new WebSocketServer({ server });

wss.on('connection', (ws) => {
  if (latest) ws.send(latest);          // render immediately, don't wait a frame

  ws.on('message', (raw) => {
    let msg;
    try { msg = JSON.parse(raw.toString()); }
    catch { rejected++; return; }
    const line = toCommand(msg);
    if (!line) { rejected++; return; }
    commands++;
    venue.stdin.write(line + '\n');
  });
});

// Translate browser JSON into the venue's keyword protocol.
//
// Validating here matters: the venue parses a fixed keyword grammar on the
// thread that owns the book, and it should never see a malformed line from an
// untrusted source. The gateway validates business rules; this validates that
// the message is even a message.
function toCommand(m) {
  const int = (v, lo, hi) => {
    const n = Number(v);
    return Number.isInteger(n) && n >= lo && n <= hi ? n : null;
  };
  switch (m && m.cmd) {
    case 'new': {
      const side = m.side === 'S' ? 'S' : m.side === 'B' ? 'B' : null;
      const type = ['L', 'M', 'I'].includes(m.type) ? m.type : 'L';
      const qty  = int(m.qty, 1, 100000000);
      // Market orders carry no price; anything else needs one on the grid.
      const px   = type === 'M' ? 0 : int(m.px, 1, 65535);
      if (!side || qty === null || (type !== 'M' && px === null)) return null;
      return `NEW side=${side} px=${px} qty=${qty} type=${type}`;
    }
    case 'cancel': {
      const cl = int(m.cl, 1, Number.MAX_SAFE_INTEGER);
      return cl === null ? null : `CANCEL cl=${cl}`;
    }
    case 'cancel_all':
      return 'CANCELALL';
    case 'sim': {
      const parts = [];
      if (m.run !== undefined) parts.push(`run=${m.run ? 1 : 0}`);
      const rate = m.rate === undefined ? null : int(m.rate, 0, 10000000);
      if (rate !== null) parts.push(`rate=${rate}`);
      return parts.length ? `SIM ${parts.join(' ')}` : null;
    }
    case 'reset':
      return 'RESET';
    default:
      return null;
  }
}

readline.createInterface({ input: venue.stdout }).on('line', (line) => {
  if (!line.startsWith('{')) return;
  latest = line;
  frames++;
  for (const ws of wss.clients) {
    if (ws.readyState !== 1) continue;
    // bufferedAmount rising means this client cannot keep up. Skip its frame
    // rather than queue: the next one is more useful than this one late.
    if (ws.bufferedAmount > 1 << 20) { dropped++; continue; }
    ws.send(line);
  }
});

server.listen(PORT, () => {
  console.log(`venue     ${VENUE} ${VENUE_ARGS.join(' ')}`);
  console.log(`terminal  http://localhost:${PORT}`);
  console.log(`websocket ws://localhost:${PORT}`);
});

for (const sig of ['SIGINT', 'SIGTERM'])
  process.on(sig, () => { venue.kill('SIGKILL'); process.exit(0); });

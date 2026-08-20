#!/usr/bin/env node
// bridge.js — puts the engine's telemetry on an HTTP port.
//
// Server-Sent Events rather than WebSockets, for three reasons: the feed is
// one-way, EventSource reconnects on its own, and it needs no npm packages at
// all. `node bridge.js` and you're running — nothing to install.
//
// The bridge always drains the engine's stdout, whether or not anyone is
// watching. If it stopped reading, the pipe buffer would fill and the engine
// would block on write — a browser tab would be able to stall a 12 M msg/s
// pipeline, which is exactly the failure the seqlock design exists to prevent.

const http = require('http');
const fs = require('fs');
const path = require('path');
const readline = require('readline');
const { spawn } = require('child_process');

const PORT = Number(process.env.PORT || 8080);
// This file lives in web/, the binary in build/ — both under the project root.
const ROOT = path.resolve(__dirname, '..');
const ENGINE = process.env.ENGINE || path.join(ROOT, 'build', 'stream');

const ENGINE_ARGS = [
  '--symbols', process.env.SYMBOLS || '4',
  '--rate',    process.env.RATE    || '8',
  '--fps',     process.env.FPS     || '30',
  '--max-live', process.env.MAX_LIVE || '400000',
];

if (!fs.existsSync(ENGINE)) {
  console.error(`No engine binary at ${ENGINE}\nRun: make`);
  process.exit(1);
}

const clients = new Set();
let latest = null;      // last frame, so a new client renders immediately
let frames = 0, dropped = 0;

const engine = spawn(ENGINE, ENGINE_ARGS, { stdio: ['ignore', 'pipe', 'inherit'] });

engine.on('error', (e) => {
  console.error(`Could not start engine: ${e.message}`);
  process.exit(1);
});
engine.on('exit', (code, sig) => {
  console.error(`Engine exited (code ${code}, signal ${sig}). Shutting down.`);
  process.exit(1);
});

readline.createInterface({ input: engine.stdout }).on('line', (line) => {
  if (!line.startsWith('{')) return;   // ignore anything that isn't a frame
  latest = line;
  frames++;
  const payload = `data: ${line}\n\n`;
  for (const res of clients) {
    // write() returning false means the socket's buffer is backing up. Skip
    // this client's frame rather than queueing: telemetry that arrives late is
    // worthless, and an unbounded queue is how a slow tab becomes a memory leak.
    if (!res.write(payload)) dropped++;
  }
});

const server = http.createServer((req, res) => {
  const url = req.url.split('?')[0];

  if (url === '/stream') {
    res.writeHead(200, {
      'Content-Type': 'text/event-stream',
      'Cache-Control': 'no-cache, no-transform',
      'Connection': 'keep-alive',
      'X-Accel-Buffering': 'no',            // stop nginx buffering the stream
      'Access-Control-Allow-Origin': '*',   // your dashboard is on another port
    });
    res.write('retry: 1000\n\n');
    if (latest) res.write(`data: ${latest}\n\n`);
    clients.add(res);
    req.on('close', () => clients.delete(res));
    return;
  }

  if (url === '/health') {
    res.writeHead(200, { 'Content-Type': 'application/json' });
    res.end(JSON.stringify({
      engine: ENGINE, args: ENGINE_ARGS,
      clients: clients.size, frames, dropped,
    }));
    return;
  }

  const file = url === '/' ? 'dashboard.html' : url.replace(/^\//, '');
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

server.listen(PORT, () => {
  console.log(`engine    ${ENGINE} ${ENGINE_ARGS.join(' ')}`);
  console.log(`dashboard http://localhost:${PORT}`);
  console.log(`feed      http://localhost:${PORT}/stream   (text/event-stream)`);
});

for (const sig of ['SIGINT', 'SIGTERM']) {
  process.on(sig, () => { engine.kill('SIGKILL'); process.exit(0); });
}

// The page's only logic: load the WebAssembly engine and draw what it returns.
// All matching, queueing, self-match prevention, market data and replication
// happen inside engine.wasm (the C++ headers in include/md/, unmodified).

const $ = (id) => document.getElementById(id);
const usd = (t) => `$${(t / 100).toFixed(2)}`;
const fmt = (n) => Number(n).toLocaleString('en-US');
const ch = (c) => c.charCodeAt(0);

const YOU = 100;
const ACTORS = { 11: ['A', 'Alice', 'a'], 12: ['B', 'Bob', 'b'], 13: ['C', 'Carol', 'c'] };
const who = (s) => (s === YOU ? 'you' : s >= 1 && s <= 9 ? `trader ${s}` : ACTORS[s] ? ACTORS[s][1] : `session ${s}`);
const GW_REJECT = ['', 'unknown session', 'duplicate client order id', 'unknown order', 'not your order', 'too many open orders'];
const ENGINE_REJECT = ['', 'zero quantity', 'unknown symbol', 'price out of range', 'invalid order id', 'duplicate order id', 'unknown order'];

let E = null; // wasm exports

function str(ptr) {
  const m = new Uint8Array(E.memory.buffer);
  let end = ptr;
  while (m[end]) end++;
  return new TextDecoder().decode(m.subarray(ptr, end));
}
const J = (ptr) => JSON.parse(str(ptr));

async function loadEngine() {
  // 85 KB: fetch the bytes once, which also sidesteps any server MIME-type quirks.
  const res = await fetch(new URL('engine.wasm', import.meta.url));
  if (!res.ok) throw new Error(`engine.wasm: HTTP ${res.status}`);
  const bytes = await res.arrayBuffer();
  const { instance } = await WebAssembly.instantiate(bytes, {});
  E = instance.exports;
  E._initialize();
  return bytes.byteLength;
}

// ───────────────────────── live market ─────────────────────────
const market = {
  speed: 6,
  side: 'B',
  type: 'L',
  priceTouched: false,
  book: { bids: [], asks: [] },
  prevQty: new Map(),
  working: new Map(),   // cl -> { id, side, type, px, qty, leaves }
  pending: new Map(),   // cl -> { side, type, px, qty } awaiting explanation
  tape: [],
  budget: 0,
};

function initMarket() {
  E.me_init(0, 0, (Math.random() * 2 ** 31) >>> 0);
  E.me_sim(0, 300);
  E.me_drain(0);
  market.working.clear();
  market.pending.clear();
  market.tape = [];
  market.prevQty.clear();
  $('story').innerHTML = '<li class="muted">Place an order and the engine\'s response will be explained here.</li>';
  refresh(true);
  if (!market.priceTouched) setDefaultPrice();
}

function setDefaultPrice() {
  const b = market.book;
  const px = market.side === 'B' ? b.bids[0]?.[0] : b.asks[0]?.[0];
  if (px) $('price').value = (px / 100).toFixed(2);
  updateTicket();
}

function refresh(force) {
  const d = J(E.me_drain(0));
  market.book = J(E.me_book(0, 9, 9));
  handleReports(d.reports, d.tape);
  if (d.tape.length) {
    market.tape = [...d.tape.reverse(), ...market.tape].slice(0, 40);
    renderTape();
  }
  renderLadder();
  renderWorking();
  if (force) renderStats();
}

function renderLadder() {
  const { bids, asks } = market.book;
  const levels = 8;
  const a = asks.slice(0, levels).reverse();
  const b = bids.slice(0, levels);
  const max = Math.max(1, ...[...a, ...b].map((l) => l[1]));
  const row = (l, side) => {
    const [px, qty, count, q] = l;
    const key = `${side}${px}`;
    const changed = market.prevQty.has(key) && market.prevQty.get(key) !== qty;
    market.prevQty.set(key, qty);
    let blocks = '';
    let shownQty = 0;
    for (const [id, oq, owner] of q) {
      shownQty += oq;
      const w = Math.max(0.6, (oq / max) * 100);
      blocks += `<i class="${owner === YOU ? 'you' : ''}" style="width:calc(${w.toFixed(2)}% - 2px)" title="order #${id} · ${fmt(oq)} · ${who(owner)}"></i>`;
    }
    if (count > q.length) blocks += `<i class="more">+${count - q.length}</i>`;
    return `<div class="lrow ${side}${changed ? ' flash' : ''}"><span class="px">${usd(px)}</span><span class="sz">${fmt(qty)}</span><span class="ct">${count}</span><div class="queue">${blocks}</div></div>`;
  };
  const bb = b[0]?.[0], ba = asks[0]?.[0];
  const spread = bb && ba ? `<div class="spread-row"><span>spread <b>${usd(ba - bb)}</b></span><span>mid <b>${usd((ba + bb) / 2)}</b></span></div>` : '<div class="spread-row"><span>one side of the book is empty</span></div>';
  $('ladder').innerHTML = a.map((l) => row(l, 'ask')).join('') + spread + b.map((l) => row(l, 'bid')).join('');
  requestAnimationFrame(() => document.querySelectorAll('.lrow.flash').forEach((r) => r.classList.remove('flash')));
}

function queuePosition(id) {
  for (const side of ['bids', 'asks']) {
    for (const [px, , count, q] of market.book[side]) {
      const i = q.findIndex((o) => o[0] === id);
      if (i >= 0) return { px, pos: i + 1, count };
    }
  }
  return null;
}

function renderWorking() {
  const ul = $('working');
  if (!market.working.size) { ul.innerHTML = '<li class="muted">None yet.</li>'; return; }
  ul.innerHTML = [...market.working.entries()].map(([cl, o]) => {
    const qp = queuePosition(o.id);
    const pos = qp ? `#${qp.pos} of ${qp.count} in line` : '';
    return `<li><span><b class="${o.side === 'B' ? 'bid-t' : 'ask-t'}">${o.side === 'B' ? 'Buy' : 'Sell'}</b> ${fmt(o.leaves)} @ ${usd(o.px)} <span class="muted">${pos}</span></span><button type="button" data-cancel="${cl}">Cancel</button></li>`;
  }).join('');
}

function renderTape() {
  $('tape').innerHTML = market.tape.map((t) => {
    const mine = t.ms === YOU || t.ts === YOU;
    const up = t.ag === 'B';
    return `<div class="tick ${up ? 'up' : 'dn'}${mine ? ' you' : ''}" title="trade #${t.ex}: ${who(t.ts)} ${up ? 'bought from' : 'sold to'} ${who(t.ms)}"><b>${up ? '▲' : '▼'} ${usd(t.px)}</b><span>${fmt(t.qty)}${mine ? ' · you' : ''}</span></div>`;
  }).join('') || '<span class="muted">Waiting for the first trade…</span>';
}

// Turn execution reports for session 100 into plain English.
function handleReports(reports, tape) {
  const mine = reports.filter((r) => r.ses === YOU);
  if (!mine.length) return;
  const byCl = new Map();
  for (const r of mine) {
    if (!byCl.has(r.cl)) byCl.set(r.cl, []);
    byCl.get(r.cl).push(r);
  }
  const tapeByExec = new Map(tape.map((t) => [t.ex, t]));
  for (const [cl, rs] of byCl) {
    const pend = market.pending.get(cl);
    let w = market.working.get(cl);
    const fills = rs.filter((r) => r.t === 'F' || r.t === 'P');
    for (const r of rs) {
      if (r.t === 'A') { w = { id: r.id, side: pend?.side ?? r.side, type: pend?.type ?? 'L', px: r.px, qty: r.qty, leaves: r.qty }; }
      if (r.t === 'L' && w) { w.leaves = r.qty; market.working.set(cl, w); }
      if ((r.t === 'F' || r.t === 'P') && w) { w.leaves = r.lv; if (r.lv === 0) market.working.delete(cl); else if (market.working.has(cl)) market.working.set(cl, w); }
      if ('CXSR'.includes(r.t)) market.working.delete(cl);
    }
    if (pend) {
      market.pending.delete(cl);
      story(explainNew(pend, rs, fills, tapeByExec, w));
    } else if (fills.length && w) {
      const qty = fills.reduce((s, r) => s + r.qty, 0);
      const t = tapeByExec.get(fills[0].ex);
      const left = fills[fills.length - 1].lv;
      story(`<span class="tag fill">filled</span>Your resting <b>${w.side === 'B' ? 'buy' : 'sell'}</b> at <b>${usd(w.px)}</b> was hit${t ? ` by ${who(t.ts)}` : ''}: <b>${fmt(qty)}</b> traded. ${left ? `${fmt(left)} still working.` : 'Fully filled.'}`);
    } else if (rs.some((r) => r.t === 'C')) {
      const c = rs.find((r) => r.t === 'C');
      const left = w?.leaves ?? c.qty;
      story(`<span class="tag gone">cancelled</span>Your ${w ? (w.side === 'B' ? 'buy' : 'sell') : 'order'} at <b>${usd(w?.px ?? c.px)}</b> was removed from the book${left ? ` (${fmt(left)} shares)` : ''}.`);
    }
  }
}

function explainNew(p, rs, fills, tapeByExec, w) {
  const sideWord = p.side === 'B' ? 'buy' : 'sell';
  const typeWord = { L: 'limit', M: 'market', I: 'IOC' }[p.type];
  const head = `Your <b>${typeWord} ${sideWord} ${fmt(p.qty)}</b>${p.type === 'M' ? '' : ` @ <b>${usd(p.px)}</b>`}`;
  const rej = rs.find((r) => r.t === 'R');
  if (rej) {
    const why = rej.rj === 6 ? ENGINE_REJECT[rej.er] : GW_REJECT[rej.rj];
    return `<span class="tag warn">rejected</span>${head} was rejected: ${why || 'invalid order'}.`;
  }
  const parts = [];
  if (fills.length) {
    const byPx = new Map();
    const cps = new Set();
    for (const f of fills) {
      byPx.set(f.px, (byPx.get(f.px) || 0) + f.qty);
      const t = tapeByExec.get(f.ex);
      if (t) cps.add(who(t.ms));
    }
    const total = fills.reduce((s, f) => s + f.qty, 0);
    const legs = [...byPx.entries()].map(([px, q]) => `${fmt(q)} @ ${usd(px)}`).join(', ');
    let s = `<span class="tag fill">traded</span>${head} traded <b>${fmt(total)}</b>: ${legs}`;
    s += cps.size ? `, against ${[...cps].join(', ')}.` : '.';
    if (byPx.size > 1) s += ` It walked ${byPx.size} price levels, best price first.`;
    const improved = p.type !== 'M' && [...byPx.keys()].some((px) => (p.side === 'B' ? px < p.px : px > p.px));
    if (improved) s += ` You got a better price than your limit: trades print at the resting order's price.`;
    parts.push(s);
  }
  const rested = rs.find((r) => r.t === 'L');
  if (rested) {
    const qp = w ? queuePosition(w.id) : null;
    const lead = fills.length ? `The remaining <b>${fmt(rested.qty)}</b>` : `${head}: nothing was available at your price or better, so all <b>${fmt(rested.qty)}</b>`;
    parts.push(`<span class="tag rest">resting</span>${lead} now rests at ${usd(rested.px)}${qp ? `, <b>#${qp.pos} of ${qp.count}</b> in line behind earlier orders at that price` : ''}.`);
  }
  const exp = rs.find((r) => r.t === 'X');
  if (exp) parts.push(`<span class="tag gone">expired</span>${fills.length ? 'The other' : head + ':'} <b>${fmt(exp.qty)}</b> ${fills.length ? 'were' : 'was'} cancelled: ${p.type === 'M' ? 'market' : 'IOC'} orders never rest in the book.`);
  const smp = rs.find((r) => r.t === 'S');
  if (smp) parts.push(`<span class="tag warn">self-match</span>${fills.length ? 'Then' : head + ':'} the next order in the book was <b>your own</b>. Self-match prevention stopped the trade and cancelled the incoming <b>${fmt(smp.qty)}</b> (cancel-newest policy).`);
  return parts.join('<br>') || `${head} was accepted.`;
}

function story(html) {
  const ol = $('story');
  if (ol.firstElementChild?.classList.contains('muted')) ol.innerHTML = '';
  const li = document.createElement('li');
  li.innerHTML = html;
  ol.prepend(li);
  while (ol.children.length > 12) ol.lastElementChild.remove();
}

function renderStats() {
  const s = J(E.me_stats(0));
  $('c-cmds').textContent = fmt(s.commands);
  $('c-execs').textContent = fmt(s.execs);
  $('c-md').textContent = fmt(s.mdMsgs);
  $('c-rep').textContent = fmt(s.repApplied);
  $('c-smp').textContent = fmt(s.smp);
  $('c-anom').textContent = fmt(s.anomalies);
  const ok = s.identical && !s.repStale && !s.crossed;
  const badge = $('rep-badge');
  badge.textContent = ok ? '✓' : '✗';
  badge.className = `badge ${ok ? 'ok' : 'bad'}`;
  $('rep-title').textContent = ok ? 'The replica matches the venue exactly' : 'Replica mismatch';
  $('rep-text').textContent = ok
    ? `Rebuilt only from ${fmt(s.mdMsgs)} public feed messages, the second order book agrees with the matching engine's book at all ${fmt(s.levels)} price levels: ${fmt(s.live)} resting orders, same sizes, same queue order. Re-checked several times a second.`
    : `The replica disagrees with the venue (stale: ${s.repStale}, gaps: ${s.repGaps}).`;
  renderBitmap(s.ask);
}

// ───────────────────────── order ticket ─────────────────────────
const TYPE_HELP = {
  L: 'Limit: trades with anything at your price or better; any remainder waits in the book at your price.',
  M: 'Market: trades immediately at whatever prices are available, walking the book; any remainder is cancelled.',
  I: 'Immediate-or-cancel: trades what it can right now at your price or better, then cancels the rest.',
};

function updateTicket() {
  const qty = Math.max(0, Math.floor(+$('qty').value || 0));
  const px = Math.round((+$('price').value || 0) * 100);
  $('price').disabled = market.type === 'M';
  $('type-help').textContent = TYPE_HELP[market.type];
  const btn = $('submit');
  btn.className = `submit${market.side === 'S' ? ' sell' : ''}`;
  btn.textContent = `${market.side === 'B' ? 'Buy' : 'Sell'} ${fmt(qty)}${market.type === 'M' ? ' at market' : ` @ ${usd(px)}`}${market.type === 'I' ? ' (IOC)' : ''}`;
  btn.disabled = !E || qty < 1 || (market.type !== 'M' && px < 1);
}

function submitOrder(side, type, px, qty) {
  const cl = E.me_submit(0, YOU, ch(side), ch(type), type === 'M' ? 0 : px, qty);
  market.pending.set(cl, { side, type, px, qty });
  refresh();
}

function wireTicket() {
  document.querySelectorAll('[data-side]').forEach((b) => b.addEventListener('click', () => {
    market.side = b.dataset.side;
    document.querySelectorAll('[data-side]').forEach((o) => o.setAttribute('aria-pressed', String(o === b)));
    if (!market.priceTouched) setDefaultPrice();
    updateTicket();
  }));
  document.querySelectorAll('[data-type]').forEach((b) => b.addEventListener('click', () => {
    market.type = b.dataset.type;
    document.querySelectorAll('[data-type]').forEach((o) => o.setAttribute('aria-pressed', String(o === b)));
    updateTicket();
  }));
  $('price').addEventListener('input', () => { market.priceTouched = true; updateTicket(); });
  $('qty').addEventListener('input', updateTicket);
  $('ticket').addEventListener('submit', (ev) => {
    ev.preventDefault();
    const qty = Math.floor(+$('qty').value);
    const px = Math.round(+$('price').value * 100);
    submitOrder(market.side, market.type, px, qty);
  });
  document.querySelectorAll('[data-quick]').forEach((b) => b.addEventListener('click', () => {
    const bb = market.book.bids[0]?.[0];
    if (b.dataset.quick === 'join' && bb) submitOrder('B', 'L', bb, 300);
    if (b.dataset.quick === 'sweep') submitOrder('B', 'M', 0, 1500);
    if (b.dataset.quick === 'ioc' && bb) submitOrder('S', 'I', bb, 200);
  }));
  $('working').addEventListener('click', (ev) => {
    const cl = ev.target.closest('[data-cancel]')?.dataset.cancel;
    if (cl) { E.me_cancel(0, YOU, +cl); refresh(); }
  });
  document.querySelectorAll('[data-speed]').forEach((b) => b.addEventListener('click', () => {
    market.speed = +b.dataset.speed;
    document.querySelectorAll('[data-speed]').forEach((o) => o.setAttribute('aria-pressed', String(o === b)));
  }));
  $('reset').addEventListener('click', () => { market.priceTouched = false; initMarket(); });
}

// Simulated market clock: the simulator has no clock of its own, the page paces it.
let last = performance.now(), lastDraw = 0, lastStats = 0;
function loop(now) {
  const dt = Math.min(0.25, (now - last) / 1000);
  last = now;
  market.budget += market.speed * dt;
  const n = Math.floor(market.budget);
  if (n > 0) { E.me_sim(0, n); market.budget -= n; }
  if (now - lastDraw > 120) { lastDraw = now; refresh(); }
  if (now - lastStats > 400) { lastStats = now; renderStats(); }
  requestAnimationFrame(loop);
}

// ───────────────────────── guided tour ─────────────────────────
const STEPS = [
  { title: 'Alice offers to sell', body: 'Alice offers 100 shares at $327.70. With nothing else in the book, she is the best (and only) offer.', cmds: [[11, 'S', 'L', 32770, 100]] },
  { title: 'Same price, later: Bob queues behind', body: 'Bob offers 100 at the same price a moment later. Price is tied, so time decides: Bob joins the back of the queue at $327.70, behind Alice.', cmds: [[12, 'S', 'L', 32770, 100]] },
  { title: 'Better price jumps the line', body: 'Bob also offers 100 at $327.69, one cent cheaper. Price beats time: this order is now the best offer, ahead of Alice, even though it arrived last.', cmds: [[12, 'S', 'L', 32769, 100]] },
  { title: 'Carol buys 250', body: "Carol will pay up to $327.70 for 250 shares. The engine walks the book: Bob's cheaper offer first, then Alice (first in line at $327.70), then part of Bob's second order. Every trade prints at the seller's price, so Carol pays $327.69 for the first 100, not her limit.", cmds: [[13, 'B', 'L', 32770, 250]] },
  { title: 'Immediate-or-cancel', body: 'Carol tries to buy 100 more, IOC at $327.69. Nothing is offered that cheaply anymore, so instead of waiting in the book the order expires.', cmds: [[13, 'B', 'I', 32769, 100]] },
  { title: 'Self-match prevention', body: "Bob tries to buy 30 at $327.70, but the only seller there is Bob himself. Trading with yourself is a wash trade, so the engine stops it and cancels Bob's incoming order (cancel-newest policy).", cmds: [[12, 'B', 'L', 32770, 30]] },
];
let step = 0;

function tourGo(k) {
  step = Math.max(0, Math.min(STEPS.length - 1, k));
  E.me_init(1, 1, 0);
  for (let i = 0; i < step; i++) for (const c of STEPS[i].cmds) E.me_submit(1, c[0], ch(c[1]), ch(c[2]), c[3], c[4]);
  E.me_drain(1);
  for (const c of STEPS[step].cmds) E.me_submit(1, c[0], ch(c[1]), ch(c[2]), c[3], c[4]);
  const d = J(E.me_drain(1));
  const book = J(E.me_book(1, 6, 6));
  const s = STEPS[step];
  $('tour-title').textContent = `${step + 1}. ${s.title}`;
  $('tour-body').textContent = s.body;
  const said = [];
  for (const t of d.tape) said.push(`${who(t.ts)} ${t.ag === 'B' ? 'bought' : 'sold'} ${t.qty} ${t.ag === 'B' ? 'from' : 'to'} ${who(t.ms)} at ${usd(t.px)}`);
  for (const r of d.reports) {
    if (r.t === 'L') said.push(`${who(r.ses)}'s ${r.side === 'B' ? 'buy' : 'sell'} of ${r.qty} rests at ${usd(r.px)}`);
    if (r.t === 'X') said.push(`${who(r.ses)}'s IOC: ${r.qty} expired unfilled`);
    if (r.t === 'S') said.push(`${who(r.ses)}'s order: self-match prevented, ${r.qty} cancelled`);
  }
  $('tour-said').innerHTML = said.map((x) => `<li>${x}</li>`).join('');
  const row = (l, side) => `<div class="mrow ${side}"><span class="px">${usd(l[0])}</span><div class="mq">${l[3].map(([, q, o]) => `<span><b class="${ACTORS[o]?.[2] || ''}">${ACTORS[o]?.[0] || '?'}</b>${q}</span>`).join('')}</div></div>`;
  const asks = book.asks.slice().reverse().map((l) => row(l, 'ask')).join('') || '<div class="mrow empty"><span class="px">no offers</span></div>';
  const bids = book.bids.map((l) => row(l, 'bid')).join('') || '<div class="mrow empty"><span class="px">no bids</span></div>';
  $('mini').innerHTML = `${asks}<div class="mid-row">asks (sell) above · bids (buy) below</div>${bids}`;
  $('steps').querySelectorAll('button').forEach((b, i) => {
    b.setAttribute('aria-selected', String(i === step));
    b.classList.toggle('done', i < step);
  });
  $('tour-prev').disabled = step === 0;
  $('tour-next').textContent = step === STEPS.length - 1 ? 'Start over' : 'Next step →';
}

function wireTour() {
  $('steps').innerHTML = STEPS.map((s, i) => `<button type="button" role="tab" aria-label="Step ${i + 1}: ${s.title}">${i + 1}</button>`).join('');
  $('steps').querySelectorAll('button').forEach((b, i) => b.addEventListener('click', () => tourGo(i)));
  $('tour-prev').addEventListener('click', () => tourGo(step - 1));
  $('tour-next').addEventListener('click', () => tourGo(step === STEPS.length - 1 ? 0 : step + 1));
  tourGo(0);
}

// ───────────────────────── why it's fast ─────────────────────────
function renderBitmap(ask) {
  const viz = $('bm-viz');
  if (ask < 0) { $('bm-path').textContent = 'No offers in the book right now.'; return; }
  const asks = market.book.asks.map((l) => l[0]);
  const top = ask >> 12, w2 = ask >> 12, b2 = (ask >> 6) & 63, w1 = ask >> 6, b1 = ask & 63;
  const onTop = new Set(asks.map((p) => p >> 12));
  const onL2 = new Set(asks.filter((p) => p >> 12 === w2).map((p) => (p >> 6) & 63));
  const onL1 = new Set(asks.filter((p) => p >> 6 === w1).map((p) => p & 63));
  const bits = (n, on, hit) => Array.from({ length: n }, (_, i) => `<i class="${i === hit ? 'hit' : on.has(i) ? 'on' : ''}"></i>`).join('');
  viz.innerHTML = `
    <div class="bm-level"><div class="cap"><span>L3 · 1 word (16 bits used)</span><span>bit ${top}</span></div><div class="bm-bits top">${bits(16, onTop, top)}</div></div>
    <div class="bm-level"><div class="cap"><span>L2 · word ${w2} of 16 (64 bits)</span><span>bit ${b2}</span></div><div class="bm-bits">${bits(64, onL2, b2)}</div></div>
    <div class="bm-level"><div class="cap"><span>L1 · word ${fmt(w1)} of 1,024 (64 bits)</span><span>bit ${b1}</span></div><div class="bm-bits">${bits(64, onL1, b1)}</div></div>`;
  $('bm-path').textContent = `Best ask now: ${usd(ask)} = tick ${fmt(ask)} → L3 bit ${top} → L2 word ${w2}, bit ${b2} → L1 word ${fmt(w1)}, bit ${b1}`;
}

function renderLayout(size) {
  // [label, bytes, colour, full name]
  const F = [['id', 8, '#bfe3ff', 'order id (uint64)'], ['px', 4, '#58d68d', 'price in ticks'], ['qty', 4, '#8ee3b0', 'remaining quantity'],
    ['nx', 4, '#b49cff', 'next order in queue'], ['pv', 4, '#cbbcff', 'previous order in queue'], ['sy', 2, '#f5b971', 'symbol'],
    ['s', 1, '#f7cc96', 'side'], ['l', 1, '#f9dcb8', 'live flag'], ['ac', 4, '#ff8f8f', 'owner account (was padding)']];
  $('layout').innerHTML = F.map(([n, b, c, full]) => `<div style="grid-column:span ${b};background:${c}" title="${full}: ${b} bytes">${n}</div>`).join('');
  $('layout').insertAdjacentHTML('afterend', `<div class="layout-scale"><span>0</span><span>8</span><span>16</span><span>24</span><span>32 bytes</span></div><p class="layout-key">${F.map(([n, b, , full]) => `<b>${n}</b> ${full} (${b})`).join(' · ')}</p>`);
  $('sizeof').innerHTML = `Checked by the engine running in your browser: <code>sizeof(Order)</code> = <b>${size}</b> bytes, so <b>${64 / size}</b> orders per 64-byte cache line.`;
}

function renderTail() {
  const rows = [['p99.99', 41576, 1266], ['max', 113035, 1441]];
  const max = 113035;
  $('tail').innerHTML = rows.map(([k, a, b]) => `<div class="bar-row"><span>${k}</span><div class="bars"><div class="bar before" style="width:${(a / max) * 100}%">${fmt(a)} ns before</div><div class="bar after" style="width:${(b / max) * 100}%">${fmt(b)} ns after</div></div></div>`).join('');
}

// ───────────────────────── speed test ─────────────────────────
function wireBench() {
  const btn = $('bench-btn');
  btn.disabled = false;
  btn.addEventListener('click', () => {
    btn.disabled = true;
    btn.textContent = 'Running…';
    setTimeout(() => {
      const N = 300000;
      const times = [];
      let res = null;
      for (let i = 0; i < 3; i++) {
        E.me_bench_prepare();               // allocation outside the timed region
        const t0 = performance.now();
        res = J(E.me_bench_run(N));
        times.push(performance.now() - t0);
      }
      times.sort((a, b) => a - b);
      const ms = times[1];
      $('b-rate').textContent = `${(N / ms / 1000).toFixed(2)}M/s`;
      $('b-time').textContent = `${fmt(N)} orders in ${ms.toFixed(0)} ms (median of 3)`;
      $('b-execs').textContent = fmt(res.execs);
      $('b-qty').textContent = `${fmt(res.tradedQty)} shares traded`;
      $('b-book').textContent = res.crossed ? 'crossed ✗' : 'uncrossed ✓';
      $('b-anom').textContent = `${fmt(res.resting)} resting · ${res.anomalies} anomalies`;
      btn.disabled = false;
      btn.textContent = 'Run again';
    }, 30);
  });
}

// ───────────────────────── start ─────────────────────────
(async () => {
  const status = $('engine-status');
  try {
    const bytes = await loadEngine();
    status.className = 'engine-status ok';
    status.textContent = `Engine running in your browser · ${Math.round(bytes / 1024)} KB of WebAssembly · same C++20 source as the native build`;
    wireTicket();
    initMarket();
    renderStats();
    wireTour();
    renderLayout(E.me_sizeof_order());
    renderTail();
    wireBench();
    requestAnimationFrame(loop);
  } catch (err) {
    console.error(err);
    status.className = 'engine-status err';
    status.textContent = 'This browser could not start the WebAssembly engine. Try a recent Chrome, Firefox, Safari or Edge.';
    renderTail();
  }
})();

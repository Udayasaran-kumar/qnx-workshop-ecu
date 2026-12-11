const $ = (id) => document.getElementById(id);
let lastTrace = 0;
let knownDtcs = new Set();
const MAX_KMH = 120;

async function post(path, body = {}) {
  const r = await fetch(path, { method: 'POST', headers: { 'content-type': 'application/json' }, body: JSON.stringify(body) });
  return r.json();
}

function showResult(ok, msg) {
  const el = $('result');
  el.textContent = msg;
  el.className = `result ${ok ? 'ok' : 'err'}`;
}

function render(s) {
  $('link').textContent = s.connected ? `Connected ${s.host}:${s.port}` : 'Offline';
  $('link').className = `pill ${s.connected ? 'on' : 'off'}`;
  $('connectBtn').textContent = s.connected ? 'Disconnect' : 'Connect';
  $('vin').textContent = s.connected ? s.vin : '—';
  $('sw').textContent = s.connected ? s.software : '—';
  $('workshop').textContent = s.connected ? s.workshop || '(empty)' : '—';
  $('session').textContent = s.session === 'extended' ? 'Extended session' : 'Default session';
  $('session').className = `badge ${s.session === 'extended' ? 'ext' : ''}`;
  $('lock').textContent = s.unlocked ? '🔓 Unlocked' : '🔒 Locked';
  $('lock').className = `badge ${s.unlocked ? 'unlocked' : 'locked'}`;
  document.querySelectorAll('[data-act], #writeForm button').forEach((b) => (b.disabled = !s.connected));

  const gauge = document.querySelector('.gauge');
  const dead = s.connected && s.speedKmh === null;
  gauge.classList.toggle('dead', dead);
  $('speed').textContent = !s.connected ? '—' : dead ? 'NO SIGNAL' : s.speedKmh.toFixed(1);
  const frac = dead || !s.connected ? (dead ? 1 : 0) : Math.min(s.speedKmh / MAX_KMH, 1);
  $('arc').style.strokeDashoffset = String(251.3 * (1 - frac));
  $('brake').className = `lamp ${s.connected && s.brakeOn ? 'on' : ''}`;
  $('misses').textContent = s.connected ? s.deadlineMisses : '0';

  const body = $('dtcBody');
  const active = s.connected ? s.dtcs : [];
  $('dtcCount').textContent = active.length;
  $('dtcCount').className = `count ${active.some((d) => d.flags.includes('confirmed')) ? 'hot' : ''}`;
  if (!active.length) {
    body.innerHTML = '<tr><td colspan="3" class="empty">No faults stored</td></tr>';
    knownDtcs = new Set();
  } else {
    body.replaceChildren(
      ...active.map((d) => {
        const tr = document.createElement('tr');
        if (!knownDtcs.has(d.code)) tr.className = 'fresh';
        const code = document.createElement('td');
        code.className = 'code';
        code.innerHTML = `${d.display}<small>0x${d.code}</small>`;
        const name = document.createElement('td');
        name.textContent = d.name;
        const flags = document.createElement('td');
        const wrap = document.createElement('div');
        wrap.className = 'flags';
        for (const f of d.flags) {
          const span = document.createElement('span');
          span.className = `flag ${f}`;
          span.textContent = f;
          wrap.append(span);
        }
        flags.append(wrap);
        tr.append(code, name, flags);
        return tr;
      }),
    );
    knownDtcs = new Set(active.map((d) => d.code));
  }

  if (s.trace.length) {
    const list = $('traceList');
    for (const l of s.trace) {
      if (l.id <= lastTrace) continue; // two overlapping polls can return the same lines
      const li = document.createElement('li');
      if (l.note) li.className = 'neg';
      const t = new Date(l.t);
      li.innerHTML = `<span class="t">${t.toLocaleTimeString([], { hour12: false })}</span><span class="${l.dir}">${l.dir === 'tx' ? '→' : '←'} ${l.dir}</span><span>${l.kind}${l.note ? ' · ' + l.note : ''}</span><span class="bytes"></span>`;
      li.lastChild.textContent = l.bytes || '(empty)';
      list.append(li);
      lastTrace = l.id;
    }
    while (list.children.length > 200) list.firstChild.remove();
    list.scrollTop = list.scrollHeight;
  }
}

async function tick() {
  try {
    const s = await (await fetch(`/api/state?after=${lastTrace}`)).json();
    render(s);
  } catch {
    /* server restarting */
  }
}

$('connect').addEventListener('submit', async (e) => {
  e.preventDefault();
  if ($('connectBtn').textContent === 'Disconnect') {
    await post('/api/disconnect');
    showResult(true, 'Disconnected');
  } else {
    showResult(true, 'Connecting…');
    const r = await post('/api/connect', { host: $('host').value.trim(), port: Number($('port').value) });
    r.ok ? showResult(true, 'Routing activated') : showResult(false, r.error || 'Connect failed');
  }
  tick();
});

$('discover').addEventListener('click', async () => {
  showResult(true, 'Sending vehicle identification request…');
  const found = await (await fetch(`/api/discover?target=${encodeURIComponent($('host').value.trim())}`)).json();
  if (!found.length) return showResult(false, 'No DoIP entity answered');
  $('host').value = found[0].host;
  showResult(true, `Found VIN ${found[0].vin} at ${found[0].host} (0x${found[0].address.toString(16).toUpperCase()})`);
});

document.querySelectorAll('[data-act]').forEach((b) =>
  b.addEventListener('click', async () => {
    const r = await post(`/api/action/${b.dataset.act}`);
    showResult(r.ok, r.message);
    tick();
  }),
);

$('writeForm').addEventListener('submit', async (e) => {
  e.preventDefault();
  const r = await post('/api/action/write', { value: $('writeVal').value });
  showResult(r.ok, r.message);
  tick();
});

tick();
setInterval(tick, 500);

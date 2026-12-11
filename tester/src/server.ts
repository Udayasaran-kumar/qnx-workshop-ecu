// Workshop tester backend: speaks DoIP/UDS to the ECU, serves a small JSON API and the web UI.
// Browsers can't open raw TCP sockets, so this process is the bridge.
import { readFile } from 'node:fs/promises';
import { createServer, type IncomingMessage, type ServerResponse } from 'node:http';
import { extname, join, normalize } from 'node:path';
import { fileURLToPath } from 'node:url';
import { DoipClient, discover, PT, type Frame } from './doip.ts';
import { dtcDisplay, expectPositive, hex, hexBytes, keyFromSeed, parseDtcs, req, u16, u32, UdsNegative, type Dtc } from './uds.ts';

const DTC_NAMES: Record<string, string> = {
  C12300: 'Wheel speed sensor signal lost',
  '500100': 'Brake light task deadline miss',
};

type TraceLine = { id: number; t: number; dir: 'tx' | 'rx'; kind: string; bytes: string; note: string };

const state = {
  connected: false,
  host: '127.0.0.1',
  port: 13400,
  vin: '',
  software: '',
  workshop: '',
  speedKmh: null as number | null,
  brakeOn: false,
  deadlineMisses: 0,
  session: 'default' as 'default' | 'extended',
  unlocked: false,
  dtcs: [] as Array<Dtc & { name: string; display: string }>,
  lastError: '',
  lastResult: '',
};

const trace: TraceLine[] = [];
let traceId = 0;
let client: DoipClient | null = null;
let quietPolling = false; // keep background polling out of the trace

const KIND: Record<number, string> = {
  [PT.ROUTING_REQ]: 'RoutingActivation',
  [PT.ROUTING_RESP]: 'RoutingActivation resp',
  [PT.DIAG]: 'Diag',
  [PT.DIAG_ACK]: 'Diag ACK',
  [PT.DIAG_NACK]: 'Diag NACK',
  [PT.GENERIC_NACK]: 'Generic NACK',
  [PT.ALIVE_REQ]: 'AliveCheck',
  [PT.ALIVE_RESP]: 'AliveCheck resp',
};

function noteFor(f: Frame): string {
  if (f.type !== PT.DIAG || f.payload.length < 5) return '';
  const u = f.payload.slice(4);
  if (u[0] === 0x7f) return `NRC 0x${hex(u[2])}`;
  return '';
}

function onTrace(dir: 'tx' | 'rx', f: Frame) {
  if (quietPolling) return;
  if (f.type === PT.DIAG_ACK) return; // noise for the viewer
  trace.push({ id: ++traceId, t: Date.now(), dir, kind: KIND[f.type] ?? `0x${hex(f.type, 4)}`, bytes: hexBytes(f.type === PT.DIAG ? f.payload.slice(4) : f.payload), note: noteFor(f) });
  if (trace.length > 300) trace.splice(0, trace.length - 300);
}

async function uds(r: Uint8Array): Promise<Uint8Array> {
  if (!client) throw new Error('not connected');
  const resp = await client.uds(r);
  if (!resp) return new Uint8Array(0);
  return expectPositive(r, resp);
}

async function quiet<T>(fn: () => Promise<T>): Promise<T> {
  quietPolling = true;
  try {
    return await fn();
  } finally {
    quietPolling = false;
  }
}

async function refreshIdentity() {
  const r = await uds(req.readDid(0xf190, 0xf195));
  // 62 F190 <17 VIN> F195 <sw...>
  state.vin = new TextDecoder().decode(r.slice(3, 20));
  state.software = new TextDecoder().decode(r.slice(22));
}

async function poll() {
  if (!client?.connected) return;
  try {
    await quiet(async () => {
      try {
        const r = await uds(req.readDid(0x0100));
        state.speedKmh = u16(r, 3) / 100;
      } catch (e) {
        if (e instanceof UdsNegative) state.speedKmh = null; // sensor unavailable
        else throw e;
      }
      const r2 = await uds(req.readDid(0x0101, 0x0102));
      state.brakeOn = r2[3] === 1;
      state.deadlineMisses = u32(r2, 6);
      const d = await uds(req.dtcByMask(0xff));
      state.dtcs = parseDtcs(d)
        .filter((x) => x.flags.some((f) => f === 'testFailed' || f === 'pending' || f === 'confirmed' || f === 'failedSinceClear'))
        .map((x) => ({ ...x, name: DTC_NAMES[x.code] ?? 'Unknown', display: dtcDisplay(x.code) }));
      if (state.session === 'extended') await uds(req.testerPresent(true));
    });
  } catch (e) {
    state.lastError = (e as Error).message;
  }
}

async function connect(host: string, port: number) {
  client?.close();
  client = new DoipClient({ host, port, trace: onTrace });
  client.onClose = () => {
    state.connected = false;
    state.session = 'default';
    state.unlocked = false;
  };
  await client.connect();
  Object.assign(state, { connected: true, host, port, session: 'default', unlocked: false, lastError: '' });
  await refreshIdentity();
  try {
    state.workshop = new TextDecoder().decode((await uds(req.readDid(0x0200))).slice(3));
  } catch {
    state.workshop = '';
  }
}

const actions: Record<string, (body: Record<string, string>) => Promise<string>> = {
  async extended() {
    await uds(req.session(0x03));
    state.session = 'extended';
    state.unlocked = false;
    return 'Extended diagnostic session';
  },
  async default() {
    await uds(req.session(0x01));
    state.session = 'default';
    state.unlocked = false;
    return 'Default session';
  },
  async unlock() {
    const seedResp = await uds(req.requestSeed());
    const seed = u32(seedResp, 2);
    if (seed === 0) {
      state.unlocked = true;
      return 'Already unlocked';
    }
    await uds(req.sendKey(keyFromSeed(seed)));
    state.unlocked = true;
    return `Unlocked (seed 0x${hex(seed, 8)})`;
  },
  async badkey() {
    await uds(req.requestSeed());
    await uds(req.sendKey(0xdeadbeef));
    return 'unexpected: wrong key accepted';
  },
  async clear() {
    await uds(req.clearDtc());
    return 'Fault memory cleared';
  },
  async restart() {
    await uds(req.routineStart(0x0201));
    return 'Wheel-speed component restarted';
  },
  async inject() {
    // Simulates a broken sensor wire. On QNX the demo kills the sensor process instead.
    if (state.session !== 'extended') await actions.extended({});
    await uds(req.routineStart(0x0202));
    return 'Sensor fault injected';
  },
  async selftest() {
    const r = await uds(req.routineStart(0xff00));
    return r[4] === 0 ? 'Self-test passed' : 'Self-test FAILED';
  },
  async reset() {
    await uds(req.reset(0x01));
    state.session = 'default';
    state.unlocked = false;
    return 'ECU hard reset';
  },
  async write(body) {
    const v = String(body.value ?? '').slice(0, 16);
    await uds(req.writeDid(0x0200, new TextEncoder().encode(v)));
    state.workshop = v;
    return `Workshop code set to "${v}"`;
  },
};

const PUBLIC = fileURLToPath(new URL('../public/', import.meta.url));
const TYPES: Record<string, string> = { '.html': 'text/html; charset=utf-8', '.js': 'text/javascript', '.css': 'text/css', '.svg': 'image/svg+xml' };

function json(res: ServerResponse, code: number, body: unknown) {
  res.writeHead(code, { 'content-type': 'application/json', 'cache-control': 'no-store' });
  res.end(JSON.stringify(body));
}

async function readBody(r: IncomingMessage): Promise<Record<string, string>> {
  let s = '';
  for await (const c of r) {
    s += c;
    if (s.length > 10_000) break;
  }
  try {
    return s ? JSON.parse(s) : {};
  } catch {
    return {};
  }
}

export function createApp() {
  return createServer(async (rq, res) => {
    const url = new URL(rq.url ?? '/', 'http://x');
    try {
      if (url.pathname === '/api/state') {
        const after = Number(url.searchParams.get('after') ?? 0);
        return json(res, 200, { ...state, trace: trace.filter((l) => l.id > after) });
      }
      if (url.pathname === '/api/discover') return json(res, 200, await discover(url.searchParams.get('target') ?? '255.255.255.255'));
      if (rq.method === 'POST' && url.pathname === '/api/connect') {
        const b = await readBody(rq);
        await connect(String(b.host || '127.0.0.1'), Number(b.port || 13400));
        return json(res, 200, { ok: true });
      }
      if (rq.method === 'POST' && url.pathname === '/api/disconnect') {
        client?.close();
        state.connected = false;
        return json(res, 200, { ok: true });
      }
      const m = url.pathname.match(/^\/api\/action\/(\w+)$/);
      if (rq.method === 'POST' && m) {
        const fn = actions[m[1]];
        if (!fn) return json(res, 404, { error: 'unknown action' });
        try {
          state.lastResult = await fn(await readBody(rq));
          state.lastError = '';
          await poll();
          return json(res, 200, { ok: true, message: state.lastResult });
        } catch (e) {
          state.lastError = (e as Error).message;
          return json(res, 200, { ok: false, message: state.lastError, nrc: e instanceof UdsNegative ? e.nrc : undefined });
        }
      }
      // static files
      const file = normalize(join(PUBLIC, url.pathname === '/' ? 'index.html' : url.pathname));
      if (!file.startsWith(PUBLIC)) return json(res, 403, { error: 'forbidden' });
      const data = await readFile(file);
      res.writeHead(200, { 'content-type': TYPES[extname(file)] ?? 'application/octet-stream' });
      res.end(data);
    } catch (e) {
      const code = (e as NodeJS.ErrnoException).code === 'ENOENT' ? 404 : 500;
      json(res, code, { error: (e as Error).message });
    }
  });
}

if (import.meta.url === `file://${process.argv[1]}`) {
  const port = Number(process.env.PORT ?? 5280);
  createApp().listen(port, () => console.log(`workshop tester on http://localhost:${port}`));
  setInterval(poll, 500);
  const host = process.env.ECU_HOST;
  if (host) connect(host, Number(process.env.ECU_PORT ?? 13400)).catch((e) => (state.lastError = e.message));
}

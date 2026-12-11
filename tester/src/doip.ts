// Minimal DoIP (ISO 13400-2) tester-side client over TCP, plus UDP vehicle identification.
import { createSocket } from 'node:dgram';
import { Socket } from 'node:net';
import { hex } from './uds.ts';

export const PT = {
  GENERIC_NACK: 0x0000,
  VEHICLE_ID_REQ: 0x0001,
  ANNOUNCE: 0x0004,
  ROUTING_REQ: 0x0005,
  ROUTING_RESP: 0x0006,
  ALIVE_REQ: 0x0007,
  ALIVE_RESP: 0x0008,
  DIAG: 0x8001,
  DIAG_ACK: 0x8002,
  DIAG_NACK: 0x8003,
} as const;

export type Frame = { type: number; payload: Uint8Array };
export type TraceFn = (dir: 'tx' | 'rx', frame: Frame) => void;

export function encode(type: number, payload: Uint8Array, version = 0x02): Uint8Array {
  const b = new Uint8Array(8 + payload.length);
  const v = new DataView(b.buffer);
  b[0] = version;
  b[1] = ~version & 0xff;
  v.setUint16(2, type);
  v.setUint32(4, payload.length);
  b.set(payload, 8);
  return b;
}

/** Split a byte stream into frames; returns frames and the unconsumed remainder. */
export function decode(buf: Uint8Array): { frames: Frame[]; rest: Uint8Array } {
  const frames: Frame[] = [];
  let o = 0;
  while (buf.length - o >= 8) {
    if ((buf[o] ^ buf[o + 1]) !== 0xff) throw new Error('DoIP header pattern broken');
    const v = new DataView(buf.buffer, buf.byteOffset + o);
    const type = v.getUint16(2);
    const len = v.getUint32(4);
    if (buf.length - o < 8 + len) break;
    frames.push({ type, payload: buf.slice(o + 8, o + 8 + len) });
    o += 8 + len;
  }
  return { frames, rest: buf.slice(o) };
}

export type Announcement = { vin: string; address: number; eid: string; host: string };

export function parseAnnouncement(p: Uint8Array, host: string): Announcement {
  return {
    vin: new TextDecoder().decode(p.slice(0, 17)),
    address: (p[17] << 8) | p[18],
    eid: Array.from(p.slice(19, 25), (x) => hex(x)).join(':'),
    host,
  };
}

/** Broadcast (or unicast) a vehicle identification request and collect answers. */
export function discover(target = '255.255.255.255', port = 13400, waitMs = 800): Promise<Announcement[]> {
  return new Promise((resolve) => {
    const sock = createSocket('udp4');
    const found: Announcement[] = [];
    sock.on('message', (msg, rinfo) => {
      try {
        for (const f of decode(new Uint8Array(msg)).frames)
          if (f.type === PT.ANNOUNCE) found.push(parseAnnouncement(f.payload, rinfo.address));
      } catch {
        /* ignore junk */
      }
    });
    sock.bind(0, () => {
      sock.setBroadcast(true);
      sock.send(encode(PT.VEHICLE_ID_REQ, new Uint8Array(0), 0xff), port, target);
    });
    setTimeout(() => {
      sock.close();
      resolve(found);
    }, waitMs);
  });
}

export class DoipClient {
  host: string;
  port: number;
  tester: number;
  ecu: number;
  trace: TraceFn;
  private sock: Socket | null = null;
  private buf = new Uint8Array(0);
  private waiters: Array<(f: Frame) => boolean> = [];
  private queue: Promise<unknown> = Promise.resolve();
  onClose: (() => void) | null = null;

  constructor(opts: { host: string; port?: number; tester?: number; ecu?: number; trace?: TraceFn }) {
    this.host = opts.host;
    this.port = opts.port ?? 13400;
    this.tester = opts.tester ?? 0x0e00;
    this.ecu = opts.ecu ?? 0x1001;
    this.trace = opts.trace ?? (() => {});
  }

  get connected() {
    return this.sock !== null;
  }

  async connect(): Promise<void> {
    const sock = new Socket();
    await new Promise<void>((res, rej) => {
      sock.once('error', rej);
      sock.connect(this.port, this.host, () => res());
    });
    sock.setNoDelay(true);
    this.sock = sock;
    sock.on('data', (d) => this.onData(new Uint8Array(d)));
    sock.on('close', () => {
      this.sock = null;
      this.onClose?.();
    });
    sock.on('error', () => {});
    const sa = Uint8Array.of(this.tester >> 8, this.tester & 0xff, 0x00, 0, 0, 0, 0);
    const resp = await this.exchange(PT.ROUTING_REQ, sa, (f) => f.type === PT.ROUTING_RESP || f.type === PT.GENERIC_NACK);
    if (resp.type !== PT.ROUTING_RESP || resp.payload[4] !== 0x10)
      throw new Error(`routing activation refused (code 0x${hex(resp.payload[4] ?? 0)})`);
  }

  close() {
    this.sock?.destroy();
    this.sock = null;
  }

  private onData(chunk: Uint8Array) {
    const merged = new Uint8Array(this.buf.length + chunk.length);
    merged.set(this.buf);
    merged.set(chunk, this.buf.length);
    const { frames, rest } = decode(merged);
    this.buf = rest;
    for (const f of frames) {
      this.trace('rx', f);
      const i = this.waiters.findIndex((w) => w(f));
      if (i >= 0) this.waiters.splice(i, 1);
    }
  }

  private send(type: number, payload: Uint8Array) {
    if (!this.sock) throw new Error('not connected');
    this.trace('tx', { type, payload });
    this.sock.write(encode(type, payload));
  }

  private exchange(type: number, payload: Uint8Array, match: (f: Frame) => boolean, timeoutMs = 2000): Promise<Frame> {
    return new Promise((resolve, reject) => {
      const t = setTimeout(() => {
        this.waiters = this.waiters.filter((w) => w !== waiter);
        reject(new Error('DoIP timeout'));
      }, timeoutMs);
      const waiter = (f: Frame) => {
        if (!match(f)) return false;
        clearTimeout(t);
        resolve(f);
        return true;
      };
      this.waiters.push(waiter);
      this.send(type, payload);
    });
  }

  /** Send one UDS request and wait for the ACK and (unless suppressed) the response. Requests are serialised. */
  uds(request: Uint8Array, timeoutMs = 2000): Promise<Uint8Array | null> {
    const run = () => this.udsNow(request, timeoutMs);
    const p = this.queue.then(run, run);
    this.queue = p.catch(() => {});
    return p;
  }

  private udsNow(request: Uint8Array, timeoutMs: number): Promise<Uint8Array | null> {
    // Suppress-positive-response bit on services that have a sub-function: expect only the DoIP ACK.
    const suppress = request.length >= 2 && (request[1] & 0x80) !== 0 && [0x10, 0x11, 0x3e, 0x31].includes(request[0]);
    const payload = new Uint8Array(4 + request.length);
    payload.set([this.tester >> 8, this.tester & 0xff, this.ecu >> 8, this.ecu & 0xff]);
    payload.set(request, 4);
    return new Promise((resolve, reject) => {
      const t = setTimeout(() => {
        this.waiters = this.waiters.filter((w) => w !== waiter);
        reject(new Error('UDS timeout'));
      }, timeoutMs);
      const finish = (fn: () => void) => {
        clearTimeout(t);
        fn();
        return true; // consumed: remove this waiter
      };
      const waiter = (f: Frame): boolean => {
        switch (f.type) {
          case PT.DIAG_NACK:
            return finish(() => reject(new Error(`DoIP diagnostic NACK 0x${hex(f.payload[4])}`)));
          case PT.GENERIC_NACK:
            return finish(() => reject(new Error(`DoIP generic NACK 0x${hex(f.payload[0])}`)));
          case PT.DIAG_ACK:
            return suppress ? finish(() => resolve(null)) : false; // keep waiting for the UDS response
          case PT.DIAG:
            return finish(() => resolve(f.payload.slice(4)));
          default:
            return false;
        }
      };
      this.waiters.push(waiter);
      this.send(PT.DIAG, payload);
    });
  }
}

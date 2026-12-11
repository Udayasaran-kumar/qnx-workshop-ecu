// UDS (ISO 14229-1) request builders and response decoding for the workshop tester.

export const NRC_NAMES: Record<number, string> = {
  0x10: 'generalReject',
  0x11: 'serviceNotSupported',
  0x12: 'subFunctionNotSupported',
  0x13: 'incorrectMessageLengthOrInvalidFormat',
  0x22: 'conditionsNotCorrect',
  0x24: 'requestSequenceError',
  0x31: 'requestOutOfRange',
  0x33: 'securityAccessDenied',
  0x35: 'invalidKey',
  0x36: 'exceededNumberOfAttempts',
  0x37: 'requiredTimeDelayNotExpired',
  0x7e: 'subFunctionNotSupportedInActiveSession',
  0x7f: 'serviceNotSupportedInActiveSession',
};

export const SERVICE_NAMES: Record<number, string> = {
  0x10: 'DiagnosticSessionControl',
  0x11: 'ECUReset',
  0x14: 'ClearDiagnosticInformation',
  0x19: 'ReadDTCInformation',
  0x22: 'ReadDataByIdentifier',
  0x27: 'SecurityAccess',
  0x2e: 'WriteDataByIdentifier',
  0x31: 'RoutineControl',
  0x3e: 'TesterPresent',
};

export class UdsNegative extends Error {
  sid: number;
  nrc: number;
  constructor(sid: number, nrc: number) {
    super(`${SERVICE_NAMES[sid] ?? `0x${hex(sid)}`} refused: NRC 0x${hex(nrc)} ${NRC_NAMES[nrc] ?? 'unknown'}`);
    this.sid = sid;
    this.nrc = nrc;
  }
}

export function hex(n: number, width = 2): string {
  return n.toString(16).toUpperCase().padStart(width, '0');
}

export function hexBytes(b: Uint8Array): string {
  return Array.from(b, (x) => hex(x)).join(' ');
}

/** Throws UdsNegative for 7F responses, checks the positive SID otherwise. */
export function expectPositive(req: Uint8Array, resp: Uint8Array): Uint8Array {
  if (resp.length >= 3 && resp[0] === 0x7f) throw new UdsNegative(resp[1], resp[2]);
  if (resp[0] !== req[0] + 0x40) throw new Error(`unexpected response 0x${hex(resp[0])} to 0x${hex(req[0])}`);
  return resp;
}

/** Demo seed/key, mirrors uds_key_from_seed() in the ECU. */
export function keyFromSeed(seed: number): number {
  let x = (seed ^ 0xc0ffee42) >>> 0;
  x = ((x << 7) | (x >>> 25)) >>> 0;
  return (x + 0x12345678) >>> 0;
}

export const u32 = (b: Uint8Array, o = 0) => ((b[o] << 24) | (b[o + 1] << 16) | (b[o + 2] << 8) | b[o + 3]) >>> 0;
export const u16 = (b: Uint8Array, o = 0) => (b[o] << 8) | b[o + 1];

export const req = {
  session: (s: number) => Uint8Array.of(0x10, s),
  reset: (t: number) => Uint8Array.of(0x11, t),
  testerPresent: (suppress = false) => Uint8Array.of(0x3e, suppress ? 0x80 : 0x00),
  readDid: (...dids: number[]) => Uint8Array.from([0x22, ...dids.flatMap((d) => [d >> 8, d & 0xff])]),
  writeDid: (did: number, data: Uint8Array) => Uint8Array.from([0x2e, did >> 8, did & 0xff, ...data]),
  requestSeed: () => Uint8Array.of(0x27, 0x01),
  sendKey: (key: number) => Uint8Array.of(0x27, 0x02, key >>> 24, (key >>> 16) & 0xff, (key >>> 8) & 0xff, key & 0xff),
  dtcByMask: (mask: number) => Uint8Array.of(0x19, 0x02, mask),
  supportedDtcs: () => Uint8Array.of(0x19, 0x0a),
  clearDtc: (group = 0xffffff) => Uint8Array.of(0x14, group >> 16, (group >> 8) & 0xff, group & 0xff),
  routineStart: (rid: number) => Uint8Array.of(0x31, 0x01, rid >> 8, rid & 0xff),
};

export type Dtc = { code: string; status: number; flags: string[] };

const STATUS_BITS = [
  'testFailed',
  'failedThisCycle',
  'pending',
  'confirmed',
  'notCompletedSinceClear',
  'failedSinceClear',
  'notCompletedThisCycle',
  'warningLamp',
];

/** Decode a 0x59 0x02 / 0x59 0x0A response into DTC records. */
export function parseDtcs(resp: Uint8Array): Dtc[] {
  const out: Dtc[] = [];
  for (let i = 3; i + 4 <= resp.length; i += 4) {
    const status = resp[i + 3];
    out.push({
      code: hex((resp[i] << 16) | (resp[i + 1] << 8) | resp[i + 2], 6),
      status,
      flags: STATUS_BITS.filter((_, bit) => status & (1 << bit)),
    });
  }
  return out;
}

/** Human-readable SAE-style name, e.g. 0xC12300 -> U0123-00 (first two bits pick P/C/B/U). */
export function dtcDisplay(code: string): string {
  const n = parseInt(code, 16);
  const letter = 'PCBU'[(n >> 22) & 0x3];
  const digits = ((n >> 8) & 0x3fff).toString(16).toUpperCase().padStart(4, '0');
  return `${letter}${digits}-${hex(n & 0xff)}`;
}

import assert from 'node:assert/strict';
import { test } from 'node:test';
import { decode, encode, parseAnnouncement, PT } from '../src/doip.ts';
import { dtcDisplay, expectPositive, keyFromSeed, parseDtcs, req, UdsNegative } from '../src/uds.ts';

test('DoIP encode/decode round trip with partial frames', () => {
  const a = encode(PT.DIAG, Uint8Array.of(0x0e, 0x00, 0x10, 0x01, 0x3e, 0x00));
  assert.deepEqual(Array.from(a.slice(0, 8)), [0x02, 0xfd, 0x80, 0x01, 0, 0, 0, 6]);
  const b = encode(PT.ALIVE_REQ, new Uint8Array(0));
  const both = new Uint8Array([...a, ...b.slice(0, 5)]);
  const r = decode(both);
  assert.equal(r.frames.length, 1);
  assert.equal(r.frames[0].type, PT.DIAG);
  assert.equal(r.rest.length, 5);
  assert.throws(() => decode(Uint8Array.of(0x02, 0x02, 0, 0, 0, 0, 0, 0)), /pattern/);
});

test('announcement parsing', () => {
  const p = new Uint8Array(32);
  p.set(new TextEncoder().encode('WQNXDEMO000000001'));
  p.set([0x10, 0x01, 2, 0, 0, 0, 0x10, 0x01], 17);
  const a = parseAnnouncement(p, '10.0.2.15');
  assert.equal(a.vin, 'WQNXDEMO000000001');
  assert.equal(a.address, 0x1001);
  assert.equal(a.eid, '02:00:00:00:10:01');
});

test('seed/key matches the C implementation', () => {
  // Reference values printed by uds_key_from_seed() in ecu/src/uds.c
  assert.equal(keyFromSeed(0x11223344), 0x0122d9e0);
  assert.equal(keyFromSeed(0xdeadbeef), 0x3b5cad07);
  assert.equal(keyFromSeed(1), 0x922b7858);
});

test('negative responses become UdsNegative with the NRC', () => {
  assert.throws(
    () => expectPositive(req.clearDtc(), Uint8Array.of(0x7f, 0x14, 0x33)),
    (e: unknown) => e instanceof UdsNegative && e.nrc === 0x33 && /securityAccessDenied/.test(e.message),
  );
  assert.deepEqual(Array.from(expectPositive(req.session(3), Uint8Array.of(0x50, 3, 0, 0x32, 1, 0xf4))), [0x50, 3, 0, 0x32, 1, 0xf4]);
});

test('DTC parsing and display', () => {
  const d = parseDtcs(Uint8Array.of(0x59, 0x02, 0x7f, 0xc1, 0x23, 0x00, 0x2f));
  assert.equal(d.length, 1);
  assert.equal(d[0].code, 'C12300');
  assert.deepEqual(d[0].flags, ['testFailed', 'failedThisCycle', 'pending', 'confirmed', 'failedSinceClear']);
  assert.equal(dtcDisplay('C12300'), 'U0123-00');
  assert.equal(dtcDisplay('500100'), 'C1001-00');
});

"""Interoperability check: drive the ECU with independent open-source testers
(python-doipclient + udsoncan) instead of our own client.

    pip install doipclient udsoncan
    python tests/interop.py [host] [port]
"""
import struct
import time
import sys

import udsoncan
from doipclient import DoIPClient
from doipclient.connectors import DoIPClientUDSConnector
from udsoncan.client import Client
from udsoncan.exceptions import NegativeResponseException
from udsoncan.services import DiagnosticSessionControl, ECUReset, ReadDTCInformation

HOST = sys.argv[1] if len(sys.argv) > 1 else "127.0.0.1"
PORT = int(sys.argv[2]) if len(sys.argv) > 2 else 13400
ECU_ADDR, TESTER_ADDR = 0x1001, 0x0E00
WHEEL_DTC = 0xC12300


def key_from_seed(seed: int) -> int:
    x = seed ^ 0xC0FFEE42
    x = ((x << 7) | (x >> 25)) & 0xFFFFFFFF
    return (x + 0x12345678) & 0xFFFFFFFF


class Ascii(udsoncan.DidCodec):
    def __init__(self, n):
        self.n = n

    def encode(self, v):
        return v.encode()

    def decode(self, b):
        return b.decode()

    def __len__(self):
        return self.n


class AnyLen(udsoncan.DidCodec):
    def encode(self, v):
        return v

    def decode(self, b):
        return b

    def __len__(self):
        raise udsoncan.DidCodec.ReadAllRemainingData


config = dict(udsoncan.configs.default_client_config)
config["data_identifiers"] = {
    0xF190: Ascii(17),
    0xF195: AnyLen(),
    0x0100: udsoncan.DidCodec(">H"),
    0x0102: udsoncan.DidCodec(">L"),
    0x0200: AnyLen(),
}
config["security_algo"] = lambda level, seed, params: struct.pack(">L", key_from_seed(struct.unpack(">L", seed)[0]))
config["use_server_timing"] = False

passed = 0


def ok(label):
    global passed
    passed += 1
    print(f"  ok  {label}")


def expect_nrc(fn, code, label):
    try:
        fn()
    except NegativeResponseException as e:
        assert e.response.code == code, f"{label}: got NRC 0x{e.response.code:02X}"
        ok(f"{label} -> NRC 0x{code:02X}")
        return
    raise AssertionError(f"{label}: expected NRC 0x{code:02X}")


doip = DoIPClient(HOST, ECU_ADDR, tcp_port=PORT, client_logical_address=TESTER_ADDR, protocol_version=2,
                  auto_reconnect_tcp=False)
info = doip.request_vehicle_identification() if PORT == 13400 else None
if info is not None:
    assert info.vin == "WQNXDEMO000000001" and info.logical_address == ECU_ADDR
    ok(f"UDP vehicle identification: VIN {info.vin}, address 0x{info.logical_address:04X}")

with Client(DoIPClientUDSConnector(doip), config=config) as c:
    # The session is ECU-wide: start from the default (locked) session, whatever another tester left.
    c.change_session(DiagnosticSessionControl.Session.defaultSession)
    assert c.read_data_by_identifier(0xF190).service_data.values[0xF190] == "WQNXDEMO000000001"
    ok("0x22 read VIN")
    speed = c.read_data_by_identifier(0x0100).service_data.values[0x0100][0] / 100
    assert 20 <= speed <= 80
    ok(f"0x22 read wheel speed = {speed:.1f} km/h")
    c.tester_present()
    ok("0x3E tester present")

    expect_nrc(lambda: c.unlock_security_access(1), 0x7F, "0x27 in default session")
    c.change_session(DiagnosticSessionControl.Session.extendedDiagnosticSession)
    ok("0x10 extended session")
    expect_nrc(lambda: c.clear_dtc(0xFFFFFF), 0x33, "0x14 clear while locked")

    c.routine_control(0x0202, 1)  # dev-only fault injection


    # On QNX the loss is detected from missing wheelsim samples (500 ms timeout + debounce), so poll.
    deadline = time.time() + 3.0
    while True:
        time.sleep(0.2)
        r = c.get_dtc_by_status_mask(0x08)
        codes = [d.id for d in r.service_data.dtcs]
        if WHEEL_DTC in codes or time.time() > deadline:
            break
    assert WHEEL_DTC in codes, codes
    ok(f"0x19 confirmed DTCs: {[hex(x) for x in codes]}")
    expect_nrc(lambda: c.read_data_by_identifier(0x0100), 0x31, "0x22 wheel speed while sensor faulty")

    c.unlock_security_access(1)
    ok("0x27 seed/key unlock")
    c.routine_control(0x0201, 1)
    ok("0x31 restart wheel-speed component")
    time.sleep(1.0)  # let the restarted sensor process reconnect before clearing
    c.clear_dtc(0xFFFFFF)
    ok("0x14 clear all DTCs")
    time.sleep(0.4)
    r = c.get_dtc_by_status_mask(0x08)
    assert not r.service_data.dtcs
    ok("0x19 no confirmed DTCs after clear")
    c.write_data_by_identifier(0x0200, b"WS-042")
    assert c.read_data_by_identifier(0x0200).service_data.values[0x0200] == b"WS-042"
    ok("0x2E write + read back workshop code")
    c.ecu_reset(ECUReset.ResetType.hardReset)
    ok("0x11 hard reset")

print(f"interop: {passed} checks passed against {HOST}:{PORT}")

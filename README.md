# Workshop-ready ECU on QNX 8.0

A diagnostic ECU for QNX 8.0 that a garage tester can talk to over Ethernet, using the same protocols real cars use: **DoIP** (ISO 13400-2) carrying **UDS** (ISO 14229-1). It reads the VIN and live data, keeps fault memory with proper debounce and aging, guards writes behind seed/key security access, and restarts a failed sensor process without rebooting the ECU.

It comes with a browser-based **workshop tester** that connects to the ECU and shows live wheel speed, fault memory, a bus trace and workshop actions.

## Where QNX is used

| QNX feature | Where | What it does |
|---|---|---|
| Separate processes, fault isolation | `ecu/qnx/ecud.c`, `ecu/qnx/wheelsim.c` | The sensor runs in its own process. If it crashes or is killed (`slay wheelsim`), the ECU keeps serving diagnostics and records DTC C12300 "signal lost". |
| Native message passing | `name_attach()` / `MsgReceive()` in ecud, `name_open()` / `MsgSend()` in wheelsim | Sensor samples travel over a named QNX channel (`/dev/name/local/ecu-vehicle`). |
| Resource manager | `resmgr_attach()` in ecud | Fault memory is a file: `cat /dev/ecu/dtc` in the QNX shell prints it. |
| Real-time scheduling | `pthread_setschedparam(SCHED_FIFO, 30)` and `clock_nanosleep(TIMER_ABSTIME)` in wheelsim | A 10 Hz periodic task. Wake-ups later than 20 ms count as deadline misses (DID 0x0102, DTC 500100). |
| Process supervision | `posix_spawn()` in ecud | UDS routine 0x0201 (after security unlock) restarts the sensor process. |
| QNX tools | `qcc`, `mkqnximage` | Cross-compiled with qcc and packed into a bootable QNX 8.0 QEMU image that starts ecud at boot. |

## Built and tested with

- **QNX version:** QNX Software Development Platform 8.0 (QNX OS 8.0.0), non-commercial QNX Everywhere licence.
- **Target:** x86_64 QNX 8.0 image built with `mkqnximage --type=qemu --arch=x86_64`, run in QEMU 11 (TCG) on an Apple Silicon Mac. The code also builds for `aarch64le` (`make qnx ARCH=aarch64le`).
- **Toolchain:** `qcc` (gcc 12.2.0, `-Vgcc_ntox86_64`), run in an Ubuntu 22.04 amd64 container because the SDP host tools are Linux/Windows only (`docker/Dockerfile`).

## Layout

```
ecu/src, ecu/include   portable C core: DoIP framing and state machine, UDS services, DTC store
ecu/qnx                QNX processes: ecud (DoIP server, message-passing channel, /dev/ecu/dtc) and wheelsim
ecu/host               single-process dev server for macOS/Linux (same core, no QNX APIs)
ecu/tests              88 C unit checks; interop.py = 15 checks with python-doipclient + udsoncan
tester/                web workshop tester (Node 24, no dependencies)
docker/                Linux host container for the QNX SDP
vm/run-qemu.sh         boots the QNX image on a Mac with DoIP and SSH forwarded to localhost
vm/snippets            mkqnximage snippets: add the binaries, start ecud, print QNX evidence at boot
```

## Build

Unit tests on any host:

```bash
cd ecu && make test
```

QNX binaries (inside a Linux x86_64 host with SDP 8.0 installed):

```bash
source ~/qnx800/qnxsdp-env.sh
cd ecu && make qnx            # -> build/qnx/x86_64/ecud, wheelsim
```

QNX image with the ECU started at boot:

```bash
mkdir ~/vm && cd ~/vm
mkqnximage --type=qemu --arch=x86_64 --tcg=yes --ssh-ident=none --hostname=qnx-ecu --noprompt
cp <repo>/vm/snippets/*.custom local/snippets/   # adds ecud + wheelsim, starts ecud at boot
sed -i "s#REPO#<repo>#" local/snippets/system_files.custom
mkqnximage --noprompt --clean
```

## Run

```bash
./vm/run-qemu.sh                                   # boots QNX; DoIP on localhost:13400, SSH on localhost:2222
ECU_HOST=127.0.0.1 node tester/src/server.ts       # then open http://localhost:5280
python ecu/tests/interop.py 127.0.0.1              # 15 protocol checks against the QNX ECU
```

In the QNX shell: `cat /dev/ecu/dtc`, `pidin | grep -e ecud -e wheelsim`, `slay wheelsim` (watch the fault appear in the tester).

## Results (QNX 8.0 in QEMU on the Mac)

`interop.py` passed all 15 checks against ecud on QNX: UDP vehicle identification, read VIN and live wheel speed, tester present, session rules, clear refused while locked (NRC 0x33), sensor process killed → DTC C12300 confirmed and wheel speed refused (NRC 0x31), seed/key unlock, restart sensor process, clear all, write and read back a workshop code, ECU reset.

## Licence

MIT, see `LICENSE`.

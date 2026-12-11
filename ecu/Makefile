# Host build (macOS/Linux) for tests and the single-process dev server.
# QNX builds use qcc in the qnx-build container; see README.md.
CC ?= cc
CFLAGS ?= -std=c11 -O2 -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wno-sign-conversion -Iinclude
SAN ?= -fsanitize=address,undefined -fno-omit-frame-pointer
BUILD := build/host
CORE := src/dtc.c src/doip.c src/uds.c

.PHONY: all test clean

all: $(BUILD)/test_core $(BUILD)/ecud-dev

$(BUILD):
	mkdir -p $@

$(BUILD)/test_core: $(CORE) tests/test_main.c include/*.h | $(BUILD)
	$(CC) $(CFLAGS) $(SAN) -o $@ $(CORE) tests/test_main.c

$(BUILD)/ecud-dev: $(CORE) host/ecud_dev.c include/*.h | $(BUILD)
	$(CC) $(CFLAGS) -D_DEFAULT_SOURCE -D_DARWIN_C_SOURCE -o $@ $(CORE) host/ecud_dev.c -lm

test: $(BUILD)/test_core
	./$(BUILD)/test_core

clean:
	rm -rf build

# ---- QNX 8.0 (run inside the qnx container after `source ~/qnx800/qnxsdp-env.sh`) ----
# make qnx            -> build/qnx/x86_64/{ecud,wheelsim}  (QEMU x86_64 target)
# make qnx ARCH=aarch64le                                   (Raspberry Pi 5 / ARM targets)
ARCH ?= x86_64
QCC ?= qcc
QCC_T := -Vgcc_nto$(ARCH)
QFLAGS := -std=gnu11 -O2 -Wall -Wextra -Iinclude -Iqnx
QBUILD := build/qnx/$(ARCH)

.PHONY: qnx
qnx: $(QBUILD)/ecud $(QBUILD)/wheelsim

$(QBUILD):
	mkdir -p $@

$(QBUILD)/ecud: $(CORE) qnx/ecud.c qnx/ecu_msg.h include/*.h | $(QBUILD)
	$(QCC) $(QCC_T) $(QFLAGS) -o $@ $(CORE) qnx/ecud.c -lsocket

$(QBUILD)/wheelsim: qnx/wheelsim.c qnx/ecu_msg.h | $(QBUILD)
	$(QCC) $(QCC_T) $(QFLAGS) -o $@ qnx/wheelsim.c -lm

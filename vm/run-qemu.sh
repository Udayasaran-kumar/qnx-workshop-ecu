#!/bin/bash
# Boot the QNX 8.0 x86_64 image (built by mkqnximage in ~/qnx-home/vm) with QEMU on the Mac.
# Software emulation (TCG); DoIP 13400 and SSH are forwarded to localhost.
#   ./vm/run-qemu.sh            console in this terminal (Ctrl-A X to quit)
#   ./vm/run-qemu.sh --log FILE  console written to FILE (background use)
cd ~/qnx-home/vm/output || exit 1
console=(-serial mon:stdio -nographic)
[ "$1" = "--log" ] && console=(-serial "file:$2" -display none -monitor none)
exec qemu-system-x86_64 -accel tcg -cpu max -smp 2 -m 1G \
  -kernel ifs.bin \
  -drive file=disk-qemu.vmdk,if=ide,id=drv0 \
  -netdev user,id=net0,hostfwd=tcp::13400-:13400,hostfwd=udp::13400-:13400,hostfwd=tcp::2222-:22 \
  -device virtio-net-pci,netdev=net0 \
  -object rng-random,filename=/dev/urandom,id=rng0 -device virtio-rng-pci,rng=rng0 \
  "${console[@]}"

#!/bin/sh
# Boot the PulseGuard QNX image under QEMU (TCG, no KVM on this VM).
# SSH to the guest: ssh -p 2222 root@127.0.0.1 (key auth, Muse's keypair).
set -e
cd "$(dirname "$0")/guest"
pkill -f "qemu-system-x86_64.*disk-qemu" 2>/dev/null || true
sleep 1
qemu-system-x86_64 \
  -m 1024 -smp 2 -cpu max \
  -kernel ifs.bin \
  -drive file=disk-qemu,format=raw,if=ide,id=drv0 \
  -display none -serial file:console.log -monitor none \
  -netdev user,id=net0,hostfwd=tcp::2222-:22 \
  -device virtio-net-pci,netdev=net0,disable-legacy=on,disable-modern=off \
  -object rng-random,filename=/dev/urandom,id=rng0 \
  -device virtio-rng-pci,rng=rng0 \
  -pidfile qemu.pid -daemonize
echo "QEMU started, pid $(cat qemu.pid)"

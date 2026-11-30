#!/bin/sh
# PulseGuard 90-second demo, run INSIDE the QNX guest (via SSH as root).
export PATH=/data/pulseguard:$PATH
echo "=== FILES ==="
ls -la /data/pulseguard
echo "=== START ==="
pulseguard-start > /data/pg.log 2>&1 &
sleep 25
echo "=== SNAPSHOT 1: steady state ==="
cat /dev/pulseguard
echo "stress on" > /dev/pulseguard
sleep 20
echo "=== SNAPSHOT 2: stress on ==="
cat /dev/pulseguard
echo "kill sampler" > /dev/pulseguard
sleep 3
echo "=== SNAPSHOT 3: just after kill sampler ==="
cat /dev/pulseguard
sleep 8
echo "=== SNAPSHOT 4: after watchdog restart ==="
cat /dev/pulseguard
echo "stress off" > /dev/pulseguard
echo "ack" > /dev/pulseguard
echo "=== DASHBOARD LOG (tail) ==="
tail -c 3000 /data/pg.log
slay pulseguard-watchdog 2>/dev/null
sleep 1
slay pulseguard-sampler pulseguard-display pulseguard-resmgr pulseguard-monitor 2>/dev/null
echo "=== DEMO DONE ==="

# PulseGuard

**A deadline-guaranteed patient-monitor core for QNX 8.0.**

A multi-process vital-signs monitor that treats an alarm as a *deadline*,
not a notification: every sample is timestamped at acquisition, the alarm
engine must latch a threshold breach within **10 ms**, and the dashboard
proves it live — latency accounting, a jitter histogram, a deadline-miss
counter — even with the CPU saturated by stress threads, and even after
the sensor process is killed mid-run and restarted by the watchdog.

Built entirely from QNX-native mechanisms: message passing with priority
inheritance, pulses (`MsgDeliverEvent`), a hand-written resource manager
(`/dev/pulseguard`), `SCHED_FIFO` priority design, `ClockCycles()`
metrology, `TimerTimeout()` sensor-loss detection, and microkernel
process isolation with supervised restart.

See [DESIGN.md](DESIGN.md) for the full architecture and the deadline
model.

## Processes

| Binary | Priority | Role |
|---|---|---|
| `pulseguard-watchdog` | 25 | Entry point. Spawns and supervises the other four; restarts any that die. |
| `pulseguard-monitor` | 41 | Alarm engine. Owns all state; enforces the 10 ms alarm deadline. |
| `pulseguard-sampler` | 30 | Simulated sensor front-end: vitals every 50 ms, scheduled anomaly episodes, stress-mode CPU hogs. |
| `pulseguard-resmgr` | 20 | Publishes `/dev/pulseguard` (read = live vitals, write = operator commands). |
| `pulseguard-display` | 15 | Console dashboard: vitals, alarm banner, latency proof, jitter histogram. |

## Build

Prerequisites: **QNX SDP 8.0** (verified with **SDP 8.0.2**, gcc 12.2.0,
target `gcc_ntox86_64`). Source the SDP environment first
(`source ~/qnx800/qnxsdp-env.sh` on Linux, or `qnxsdp-env.bat` on
Windows), then:

```sh
make            # builds all five binaries with qcc for x86_64
make stage      # copies binaries + pulseguard-start into ./stage/bin
```

Verified: all five binaries compile cleanly with `-Wall -Wextra`
(no warnings) under SDP 8.0.2.

## Run in QEMU (verified end-to-end)

PulseGuard runs on the standard `mkqnximage` QEMU target
(QNX OS 8.0.0, x86_64):

1. In a fresh `mkqnximage` working folder, copy
   `image/data_files.custom.template` to
   `local/snippets/data_files.custom` and point its paths at your
   staged binaries (`make stage` output). This places the five
   binaries and the launcher in the image's data partition as
   `/data/pulseguard/...`.
2. Build the image:

   ```sh
   mkqnximage --type=qemu --arch=x86_64 \
              --ssh-ident=$HOME/.ssh/id_ed25519.pub \
              --hostname=pulseguard --noprompt --force --build
   # outputs: output/disk-qemu (~157 MB) and output/ifs.bin (~11 MB)
   ```

3. Boot it with QEMU (see `image/run-guest.sh` for the exact,
   verified invocation; TCG emulation, no KVM required) and log in
   on the serial console, or SSH in as root with the baked-in key.
4. Start PulseGuard:

   ```sh
   export PATH=$PATH:/data/pulseguard
   pulseguard-start          # starts the watchdog, which starts everything
   ```

`image/demo-guest.sh` runs the full 90-second demo below inside the
guest. Verified demo results (QEMU/TCG): steady state with
`deadline_misses = 0`, stress mode still at 0 misses (worst measured
alarm latency 544 µs against the 10 ms deadline), a killed sampler
restarted by the watchdog (restart counter = 1), and a real
DESATURATION alarm latched when SpO₂ fell to 84.2%.

The dashboard renders on the console. From a second shell you can also
supervise the "device" directly:

```sh
cat /dev/pulseguard                       # live vitals + alarm state
```

## The demo (about 90 seconds)

1. **Steady state.** Dashboard shows normal vitals, jitter histogram
   filling in around the 50 ms period, zero deadline misses.
2. **Anomaly.** Every ~15–35 s the sampler injects a tachycardia or
   desaturation episode (~4 s). The alarm banner latches; the dashboard
   shows the measured acquire→latch latency against the 10 ms deadline.
3. **Stress.** `echo "stress on" > /dev/pulseguard` — four CPU hogs at
   priority 5 saturate the machine. Wait for the next anomaly: the
   deadline still holds, miss count unchanged. `stress off` to stop.
4. **Kill the sensor.** `echo "kill sampler" > /dev/pulseguard` (or
   `slay pulseguard-sampler`). Within 500 ms the monitor raises
   **SENSOR LOST**; the watchdog restarts the sampler; samples resume;
   the alarm clears and the restart counter on the dashboard reads 1.
5. **Acknowledge.** During an alarm, `echo "ack" > /dev/pulseguard`
   stops the once-per-second escalation pulses.

## Layout

```
DESIGN.md          architecture, deadline model, judging-criteria map
Makefile           qcc build for the x86_64 QEMU target
pulseguard-start   launcher (watchdog mode, or --direct for debugging)
image/             mkqnximage snippet template + verified QEMU boot
                   and in-guest demo scripts
src/
  pulseguard.h     shared protocol: names, priorities, messages, thresholds
  sampler.c        sensor front-end + stress hogs
  monitor.c        alarm engine, state owner, deadline accounting
  resmgr.c         /dev/pulseguard resource manager
  display.c        console dashboard
  watchdog.c       supervisor: spawn, waitpid, restart, status
```

## Notes

* QEMU here runs under TCG emulation (no KVM), so absolute timings are
  noisier than on hardware. PulseGuard reports *relative* behaviour —
  deadline compliance with stress on vs. off — rather than claiming
  bare-metal figures.
* Licence: MIT (see `LICENSE`).

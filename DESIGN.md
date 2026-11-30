# PulseGuard — Design

**A deadline-guaranteed patient-monitor core for QNX 8.0.**

PulseGuard is a multi-process vital-signs monitor that treats an alarm the way
a real medical device must: as a *deadline*, not a notification. Every sample is
timestamped at acquisition with `ClockCycles()`; the alarm engine must latch a
threshold breach and notify the display within **10 ms** of that timestamp —
and it *proves* it, live, with per-sample latency accounting, a jitter
histogram, and a deadline-miss counter, even while the machine is deliberately
loaded with CPU hogs or a sensor process is killed mid-run.

Category: **Robotics & Medical**. Also targets the **Best Use of QNX-specific
Technologies** bonus: the design is built entirely from mechanisms that only
exist (or only behave this way) on QNX — native message passing with priority
inheritance, pulses, resource managers, priority scheduling, and microkernel
process isolation with supervised restart.

---

## 1. Process architecture

Five small processes, one job each, communicating only through QNX native IPC.
No shared memory, no shared fate: any process can die and be restarted without
taking the monitor down.

| Process | Binary | Priority (SCHED_FIFO) | Job |
|---|---|---|---|
| Sampler | `pulseguard-sampler` | 30 | Simulates the sensor front-end. Produces a vital-signs sample every 50 ms, timestamps it, sends it to the monitor. Owns the stress-mode CPU hogs. |
| Monitor | `pulseguard-monitor` | 41 (highest) | The alarm engine. Owns all state: current vitals, alarm state, latency/jitter statistics. Detects threshold breaches against a hard 10 ms deadline, detects sensor loss, notifies the display by pulse. |
| Resource manager | `pulseguard-resmgr` | 20 | Publishes the monitor as a file: `/dev/pulseguard`. `read` returns live vitals + alarm state as text; `write` accepts operator commands (`stress on`, `kill sampler`, `ack`). |
| Display | `pulseguard-display` | 15 | Console dashboard. Registers a pulse with the monitor for instant alarm wake-up, refreshes 4×/s, renders vitals, alarm banner, latency stats and the jitter histogram. |
| Watchdog | `pulseguard-watchdog` | 25 | The supervisor and entry point. Spawns the other four in dependency order, `waitpid()`s them, restarts any that die, counts restarts, answers status queries. |

```
                 timer pulse (50 ms)
                        │
                        ▼
   ┌────────────┐  PG_SAMPLE (MsgSend)   ┌──────────────────────┐
   │  SAMPLER   │ ─────────────────────► │       MONITOR        │
   │  prio 30   │ ◄───────────────────── │       prio 41        │
   └────────────┘   immediate MsgReply   │  state · alarms ·    │
        ▲                                │  latency · jitter    │
        │ PG_SET_STRESS                  └──────────────────────┘
        │                                   ▲        │        │
        │                    PG_GET_SNAPSHOT│        │        │ PG_PULSE_ALARM
        │                                   │        │        │ (MsgDeliverEvent)
   ┌────────────┐        ┌────────────┐     │        ▼        ▼
   │  WATCHDOG  │ spawn/ │ /dev/      │     │   ┌────────────┐
   │  prio 25   │ waitpid│ pulseguard │─────┘   │  DISPLAY   │
   │  restarts  │───────►│  (resmgr)  │  read/  │  prio 15   │
   └────────────┘        └────────────┘  write  └────────────┘
      spawns & supervises all four;        operator: cat / echo
      PG_KILL_SAMPLER for the fault demo
```

Startup order (watchdog): **monitor → resmgr → display → sampler**. The
monitor must exist before the sampler tries to `name_open()` it; the sampler
goes last because it is the only process whose absence the system is designed
to tolerate and report (`SENSOR LOST`).

## 2. QNX mechanisms used — and why each one earns its place

| Mechanism | Where | Why it matters |
|---|---|---|
| `MsgSend` / `MsgReceive` / `MsgReply` on channels | Everywhere | Synchronous, copy-based IPC is the QNX way: no shared-memory races, and the sender blocks until the receiver has the data — back-pressure is built in. |
| **Priority inheritance across messages** | Sampler → monitor | When a message arrives, QNX runs the receiving thread at the *sender's* priority and `MsgReceive` returns the highest-priority queued sender first. The monitor therefore processes alarm-bearing samples at elevated priority automatically — no priority inversion between a low-priority snapshot query and a critical sample. |
| Pulses (`SIGEV_PULSE_INIT`, `timer_create`) | Sampler tick; monitor → display alarm | Pulses are non-blocking, queued, prioritised notifications — the right tool for "wake up now" signals that must never stall the sender. The sampler's 50 ms cadence is a timer pulse on its own channel; the alarm path is a pulse delivered to the display's channel. |
| `MsgDeliverEvent` | Monitor → display | The monitor stores the display's `struct sigevent` (sent in a `PG_REGISTER_EVENT` message) and fires it the moment an alarm latches — the display wakes out of `MsgReceive` immediately instead of waiting for its next 250 ms refresh. Unacknowledged alarms are re-delivered every second (escalation). |
| `name_attach` / `name_open` | All inter-process rendezvous | Processes find each other by well-known names (`pulseguard/monitor`, …), never by pid or address. A restarted sampler re-registers the same name; clients re-open it and carry on. |
| Resource manager (`resmgr_attach`, `iofunc_*`) | `/dev/pulseguard` | The distinctly-QNX move: the whole monitor becomes a filesystem object. `cat /dev/pulseguard` shows live vitals; `echo "stress on" > /dev/pulseguard` drives the demo. Any tool — shell, logger, test harness — can supervise the device with no client library. |
| `SCHED_FIFO` fixed priorities | All processes | Deterministic pre-emption: the alarm engine (41) always pre-empts the sampler (30), which pre-empts the dashboard (15) and the stress hogs (5). Priorities are set with `SchedSet()` at startup; hogs run *only* in time nobody else wants. |
| `ClockCycles()` + `SYSPAGE_ENTRY(qtime)->cycles_per_sec` | Sampler, monitor | The free-running CPU cycle counter is the only honest way to measure sub-millisecond latency and period jitter. All timestamps travel inside the messages they describe. |
| `TimerTimeout()` (`_NTO_TIMEOUT_RECEIVE`) | Monitor, display | Bounds a blocking `MsgReceive`. In the monitor it is the **sensor-loss watchdog**: if no sample arrives within 500 ms, the receive times out and the monitor raises `SENSOR LOST` itself. In the display it paces the 4 Hz refresh between alarm pulses. |
| Process isolation + supervised restart | Watchdog | The microkernel story, demonstrated: `slay` the sampler and the monitor keeps running, flags `SENSOR LOST`, the watchdog restarts the sampler, samples resume, the alarm clears. A crashed "driver" is a blip, not a dead patient monitor. |

## 3. The alarm deadline model

* **Sample period:** 50 ms (20 Hz numeric vitals).
* **Acquisition timestamp:** the sampler stamps each sample with
  `ClockCycles()` in the same tick that generates it.
* **Deadline:** from acquisition timestamp to *alarm latched and display
  notified* must be **≤ 10 ms** whenever the sample breaches a threshold.
* **Reply-first rule:** the monitor `MsgReply()`s the sampler immediately after
  copying the sample, *then* evaluates it — so the sampler's cadence is never
  coupled to monitor processing time, and the measured latency is the true
  end-to-end path (send → receive → evaluate → latch → pulse).
* **Accounting, per sample:** processing latency (acquisition → evaluation
  complete); for alarm samples, alarm latency and a deadline-miss counter if
  it exceeds 10 ms; worst-case alarm latency retained.
* **Period jitter:** difference between consecutive acquisition timestamps vs.
  the nominal 50 ms period, bucketed into an 8-bin histogram
  (≤10 µs … >1 ms) shown live on the dashboard.
* **Thresholds (adult defaults):** HR < 50 or > 120 bpm, SpO₂ < 90 %,
  systolic BP > 180 or < 90 mmHg. A breach must clear on its own as values
  normalise; `ack` (via `/dev/pulseguard`) silences escalation, not the alarm.

Honesty note for the demo: QEMU here runs under TCG emulation (no KVM), so
absolute numbers are noisier than on hardware. PulseGuard therefore reports
*relative* behaviour — latency and miss counts with stress on vs. off — rather
than claiming bare-metal microsecond figures.

## 4. Stress mode

`echo "stress on" > /dev/pulseguard` (or at startup) tells the sampler to
spawn `PG_STRESS_THREADS` (4) busy-loop threads at priority 5, SCHED_FIFO.
They saturate every idle cycle. Because they sit far below the alarm path
(sampler 30, monitor 41), QNX pre-emption means the deadline story must not
change: same miss count, same worst-case latency, visibly busier machine.
That contrast — CPU pegged, deadlines intact — is the centrepiece of the demo
video. `stress off` stops and joins the threads.

## 5. Watchdog and fault injection

The watchdog spawns the four workers with `spawnlp(P_NOWAIT, …)`, then blocks
in `waitpid()`. Any child exit is logged with a timestamp; the child is
respawned after a short delay and a per-role restart counter (kept behind a
mutex, served by a status thread via `PG_GET_STATUS`) is incremented.

Two scripted faults for the demo:

1. **Kill the sampler** — `echo "kill sampler" > /dev/pulseguard` (the resmgr
   forwards `PG_KILL_SAMPLER` to the watchdog, which `SIGKILL`s the sampler)
   or simply `slay pulseguard-sampler`. Expected on-screen sequence:
   samples stop → monitor raises `SENSOR LOST` within 500 ms → watchdog
   restarts the sampler → samples resume → alarm clears, restart count = 1.
2. **Stress + anomaly** — with stress on, the sampler's next scheduled anomaly
   episode (tachycardia or desaturation, injected every ~15–35 s) must still
   latch within the 10 ms deadline.

## 6. `/dev/pulseguard` interface

`read` (e.g. `cat /dev/pulseguard`) returns a fresh text snapshot, e.g.:

```
heart_rate_bpm=138.2
spo2_pct=96.1
systolic_mmhg=121.4
diastolic_mmhg=79.8
resp_per_min=14.0
alarm=TACHYCARDIA
alarm_latency_ns=812340
worst_alarm_latency_ns=1932210
deadline_misses=0
samples=4211
stress=on
```

`write` accepts one command per write: `stress on`, `stress off`,
`kill sampler`, `ack`. Unknown commands are rejected with `EINVAL`.

## 7. How this maps to the judging criteria

| Criterion | Where PulseGuard answers it |
|---|---|
| **Technological Implementation** | Real QNX internals, not POSIX wallpaper: native message passing with priority inheritance, pulses + `MsgDeliverEvent`, a hand-written resource manager on the `iofunc` layer, `ClockCycles()` metrology, `TimerTimeout` sensor-loss detection, FIFO priority design. It genuinely runs on QNX 8.0 in QEMU (Stage-1 screen). |
| **Design** | Five single-responsibility processes with a written deadline model, explicit state ownership (the monitor owns all state; everyone else queries or renders), a file-based operator interface, and a scripted demo (stress, kill, recover) designed before the code. |
| **Potential Impact** | Alarm latency is a patient-safety property in real monitors, infusion pumps and ventilators. PulseGuard is a minimal, inspectable reference core showing how an RTOS turns "the alarm fired" into "the alarm fired *within a proven bound*" — and how fault isolation keeps one crashed component from becoming a silent monitor. |
| **Innovation & AI Creativity** | The system *grades itself in public*: live jitter histograms, deadline-miss counters and latency proof on the dashboard, plus self-inflicted faults (CPU stress, process kill) as a built-in demonstration. Determinism you can watch, not a claim in a slide deck. |
| **Best Use of QNX-specific Technologies (bonus)** | The feature list is the bonus rubric: message passing, pulses, resource managers, priority scheduling/inheritance, microkernel isolation with supervised restart — each used for the thing it is actually for, and each visible in the demo. |

A companion codelab ("Read a patient's vitals from `/dev/pulseguard` in 20
lines of C") is planned once the build is green, to contend for the Best
Codelab/Tutorial bonus as well.

## 8. Open items that depend on the installed SDP

* Exact `qcc` target spelling for the QEMU x86_64 image in SDP 8.0
  (Makefile currently uses `-Vgcc_ntox86_64`).
* `mkqnximage` invocation details for adding the five binaries + start script
  to the QEMU image (see README, marked TODO).
* Verify the stored-`rcvid` lifetime for `MsgDeliverEvent` after `MsgReply`
  against the SDP 8.0 documentation (see TODO in `monitor.c`).

/*
 * pulseguard.h — shared protocol for the PulseGuard patient-monitor core.
 *
 * Every PulseGuard process includes this header. It defines the rendezvous
 * names, the fixed scheduling priorities, the message protocol spoken over
 * QNX native message passing, and the vital-signs thresholds.
 *
 * Design rule: the monitor process owns ALL state. The sampler produces,
 * the display renders, the resource manager republishes, the watchdog
 * supervises. Nobody else keeps a copy of the truth.
 */
#ifndef PULSEGUARD_H
#define PULSEGUARD_H

#include <stdint.h>
#include <signal.h>        /* struct sigevent */
#include <sys/neutrino.h>  /* _PULSE_CODE_MINAVAIL */

/* ------------------------------------------------------------------ */
/* Rendezvous names (name_attach / name_open) and the device path      */
/* ------------------------------------------------------------------ */
#define PG_NAME_SAMPLER   "pulseguard/sampler"
#define PG_NAME_MONITOR   "pulseguard/monitor"
#define PG_NAME_WATCHDOG  "pulseguard/watchdog"
#define PG_DEV_PATH       "/dev/pulseguard"

/* ------------------------------------------------------------------ */
/* Fixed SCHED_FIFO priorities. The alarm path outranks everything;    */
/* the stress hogs sit at the bottom and only eat idle time.           */
/* ------------------------------------------------------------------ */
#define PG_PRIO_MONITOR   41
#define PG_PRIO_SAMPLER   30
#define PG_PRIO_WATCHDOG  25
#define PG_PRIO_RESMGR    20
#define PG_PRIO_DISPLAY   15
#define PG_PRIO_STRESS     5

/* ------------------------------------------------------------------ */
/* Timing model (nanoseconds unless noted)                             */
/* ------------------------------------------------------------------ */
#define PG_SAMPLE_PERIOD_NS   50000000ull   /* sampler cadence: 50 ms   */
#define PG_ALARM_DEADLINE_NS  10000000ull   /* acquire -> latch: 10 ms  */
#define PG_SENSOR_TIMEOUT_NS 500000000ull   /* no sample => SENSOR LOST */
#define PG_DISPLAY_PERIOD_NS 250000000ull   /* dashboard refresh: 4 Hz  */
#define PG_ESCALATE_NS       1000000000ull  /* re-notify unacked alarms */

/* Pulse codes (on per-process private channels) */
#define PG_PULSE_TICK   (_PULSE_CODE_MINAVAIL + 0)  /* sampler timer    */
#define PG_PULSE_ALARM  (_PULSE_CODE_MINAVAIL + 1)  /* monitor->display */

/* ------------------------------------------------------------------ */
/* Alarm thresholds (adult defaults)                                   */
/* ------------------------------------------------------------------ */
#define PG_HR_LOW     50.0f
#define PG_HR_HIGH   120.0f
#define PG_SPO2_LOW   90.0f
#define PG_SYS_HIGH  180.0f
#define PG_SYS_LOW    90.0f

/* Stress mode: number of busy-loop threads the sampler spawns */
#define PG_STRESS_THREADS 4

/* Jitter histogram: |period error| bins, microseconds edges */
#define PG_HIST_BINS 8
static const uint32_t pg_hist_edges_us[PG_HIST_BINS - 1] =
    { 10, 25, 50, 100, 250, 500, 1000 };

/* ------------------------------------------------------------------ */
/* Message protocol. Every message starts with pg_hdr_t. Types are     */
/* kept clear of the _IO_* range even though only the resmgr channel   */
/* ever sees real _IO messages.                                        */
/* ------------------------------------------------------------------ */
typedef struct {
    uint16_t type;
    uint16_t subtype;
} pg_hdr_t;

enum {
    PG_TYPE_SAMPLE = 0x200,   /* sampler  -> monitor : one vital sample */
    PG_TYPE_GET_SNAPSHOT,     /* resmgr/display -> monitor : state    */
    PG_TYPE_REGISTER_EVENT,   /* display  -> monitor : alarm sigevent */
    PG_TYPE_ACK_ALARM,        /* resmgr   -> monitor : operator ack   */
    PG_TYPE_SET_STRESS,       /* resmgr   -> sampler : stress on/off  */
    PG_TYPE_GET_STATUS,       /* display  -> watchdog: restart counts */
    PG_TYPE_KILL_SAMPLER      /* resmgr   -> watchdog: fault injection*/
};

/* Sampler -> monitor. taken_cycles is ClockCycles() at acquisition;
 * the alarm deadline is measured against it. */
typedef struct {
    pg_hdr_t hdr;
    uint64_t taken_cycles;
    uint32_t seq;
    float    heart_rate_bpm;
    float    spo2_pct;
    float    sys_bp_mmhg;
    float    dia_bp_mmhg;
    float    resp_per_min;
} pg_sample_msg_t;

/* Generic immediate reply (monitor replies to the sampler BEFORE it
 * evaluates the sample, so the sampler's cadence is never coupled to
 * monitor processing time). */
typedef struct {
    pg_hdr_t hdr;
    int32_t  status;          /* EOK or an errno value */
} pg_reply_t;

/* Display -> monitor: "deliver this event to me when an alarm latches". */
typedef struct {
    pg_hdr_t      hdr;
    struct sigevent event;
} pg_register_msg_t;

/* Resmgr -> sampler / watchdog control messages. */
typedef struct {
    pg_hdr_t hdr;
    int32_t  on;              /* SET_STRESS: 0 = off, 1 = on */
} pg_control_msg_t;

/* Monitor -> requester: the full state snapshot. Filled by the monitor
 * on PG_TYPE_GET_SNAPSHOT; also the reply payload for that message. */
typedef struct {
    pg_hdr_t hdr;
    uint64_t now_cycles;
    uint64_t last_sample_cycles;   /* 0 if no sample yet */
    uint32_t seq;
    float    heart_rate_bpm;
    float    spo2_pct;
    float    sys_bp_mmhg;
    float    dia_bp_mmhg;
    float    resp_per_min;
    int32_t  alarm_active;
    char     alarm_text[64];       /* "TACHYCARDIA", "SENSOR LOST", "" */
    int32_t  alarm_acked;
    uint64_t last_latency_ns;      /* acquire -> evaluated, last sample */
    uint64_t last_alarm_latency_ns;
    uint64_t worst_alarm_latency_ns;
    uint32_t deadline_misses;
    uint32_t alarm_count;
    uint32_t samples_seen;
    int32_t  sensor_lost;
    int32_t  stress_on;
    uint32_t jitter_hist[PG_HIST_BINS];
} pg_snapshot_t;

/* Watchdog -> requester: supervision status. */
typedef struct {
    pg_hdr_t hdr;
    uint32_t sampler_restarts;
    uint32_t monitor_restarts;
    uint32_t resmgr_restarts;
    uint32_t display_restarts;
    uint32_t children_running;
} pg_status_t;

#endif /* PULSEGUARD_H */

/*
 * monitor.c — PulseGuard alarm engine. The heart of the system.
 *
 * Runs at PG_PRIO_MONITOR (the highest priority in the system) and owns
 * ALL state: latest vitals, alarm state, latency and jitter statistics.
 * Everyone else either feeds it (sampler), queries it (resmgr, display),
 * or registers for its alarm pulse (display).
 *
 * Deadline discipline:
 *  - Each sample carries ClockCycles() from acquisition.
 *  - The sampler is MsgReply()d IMMEDIATELY after the sample is copied,
 *    before evaluation — its 50 ms cadence never waits on us.
 *  - Evaluation then measures acquire->evaluated latency. If the sample
 *    breaches a threshold, the alarm must be latched (and the display
 *    pulse delivered) within PG_ALARM_DEADLINE_NS of acquisition, or
 *    the deadline-miss counter increments. No silent failures: a miss
 *    is a statistic on the dashboard, not a hope.
 *
 * Sensor loss: the receive is bounded with TimerTimeout(). If no
 * sample arrives within PG_SENSOR_TIMEOUT_NS, the monitor raises
 * SENSOR LOST itself — a dead sensor must look like an alarm, never
 * like a healthy patient.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <time.h>
#include <inttypes.h>
#include <sys/neutrino.h>
#include <sys/dispatch.h>
#include <sys/syspage.h>

#include "pulseguard.h"

typedef union {
    pg_hdr_t          hdr;
    pg_sample_msg_t   sample;
    pg_register_msg_t reg;
    pg_control_msg_t  ctl;
    struct _pulse     pulse;
} pg_recv_t;

/* ------------------------- state (single-threaded owner) --------- */
static uint64_t cps;                    /* cycles per second */
static pg_snapshot_t st;                /* the truth, see pulseguard.h */
static uint64_t prev_sample_cycles;     /* for period jitter */
static uint64_t alarm_since_cycles;     /* when the alarm latched */
static uint64_t last_notify_cycles;     /* last display notification */

/* The display's registered alarm event. */
static int             disp_registered = 0;
static int             disp_rcvid = -1;
static struct sigevent disp_event;

static uint64_t cycles_to_ns(uint64_t cycles)
{
    return (uint64_t)((cycles * 1000000000ull) / cps);
}

static int hist_bin(uint64_t err_ns)
{
    uint64_t us = err_ns / 1000;
    for (int i = 0; i < PG_HIST_BINS - 1; i++)
        if (us < pg_hist_edges_us[i])
            return i;
    return PG_HIST_BINS - 1;
}

static const char *check_thresholds(const pg_sample_msg_t *s)
{
    if (s->spo2_pct      <  PG_SPO2_LOW)  return "DESATURATION";
    if (s->heart_rate_bpm > PG_HR_HIGH)   return "TACHYCARDIA";
    if (s->heart_rate_bpm < PG_HR_LOW)    return "BRADYCARDIA";
    if (s->sys_bp_mmhg   >  PG_SYS_HIGH)  return "HYPERTENSION";
    if (s->sys_bp_mmhg   <  PG_SYS_LOW)   return "HYPOTENSION";
    return NULL;
}

static void notify_display(void)
{
    if (!disp_registered)
        return;
    /* TODO(SDP): confirm the stored-rcvid lifetime for MsgDeliverEvent
     * after the registration message has been MsgReply()d, against the
     * QNX 8.0 docs. This is the documented registration pattern; if the
     * installed headers disagree, fall back to delivering on the
     * display's own channel coid carried in the sigevent. */
    MsgDeliverEvent(disp_rcvid, &disp_event);
    last_notify_cycles = ClockCycles();
}

static void raise_alarm(const char *text, uint64_t now)
{
    if (!st.alarm_active || strcmp(st.alarm_text, text) != 0) {
        st.alarm_active = 1;
        st.alarm_acked = 0;
        snprintf(st.alarm_text, sizeof(st.alarm_text), "%s", text);
        alarm_since_cycles = now;
        st.alarm_count++;
        notify_display();
    }
}

static void clear_alarm(void)
{
    st.alarm_active = 0;
    st.alarm_acked = 0;
    st.alarm_text[0] = '\0';
}

static void handle_sample(const pg_sample_msg_t *s)
{
    uint64_t now = ClockCycles();

    /* Period jitter: acquisition-to-acquisition vs. the nominal period. */
    if (prev_sample_cycles != 0) {
        uint64_t period = s->taken_cycles - prev_sample_cycles;
        uint64_t nominal = (PG_SAMPLE_PERIOD_NS * cps) / 1000000000ull;
        uint64_t err = (period > nominal) ? period - nominal
                                          : nominal - period;
        st.jitter_hist[hist_bin(cycles_to_ns(err))]++;
    }
    prev_sample_cycles = s->taken_cycles;

    st.samples_seen++;
    st.seq = s->seq;
    st.last_sample_cycles = s->taken_cycles;
    st.heart_rate_bpm = s->heart_rate_bpm;
    st.spo2_pct       = s->spo2_pct;
    st.sys_bp_mmhg    = s->sys_bp_mmhg;
    st.dia_bp_mmhg    = s->dia_bp_mmhg;
    st.resp_per_min   = s->resp_per_min;
    st.sensor_lost = 0;

    const char *breach = check_thresholds(s);
    if (breach != NULL) {
        raise_alarm(breach, now);
        uint64_t lat = cycles_to_ns(now - s->taken_cycles);
        st.last_alarm_latency_ns = lat;
        if (lat > st.worst_alarm_latency_ns)
            st.worst_alarm_latency_ns = lat;
        if (lat > PG_ALARM_DEADLINE_NS)
            st.deadline_misses++;
        /* Escalation: re-notify while an alarm stays unacknowledged. */
        if (!st.alarm_acked &&
            cycles_to_ns(now - last_notify_cycles) > PG_ESCALATE_NS)
            notify_display();
    } else if (st.alarm_active &&
               strcmp(st.alarm_text, "SENSOR LOST") != 0) {
        clear_alarm();
    }

    st.last_latency_ns = cycles_to_ns(now - s->taken_cycles);
}

static void handle_sensor_timeout(void)
{
    if (st.samples_seen > 0 && !st.sensor_lost) {
        st.sensor_lost = 1;
        raise_alarm("SENSOR LOST", ClockCycles());
    }
}

int main(int argc, char **argv)
{
    (void)argc; (void)argv;

    struct sched_param sp;
    memset(&sp, 0, sizeof(sp));
    sp.sched_priority = PG_PRIO_MONITOR;
    if (SchedSet(0, 0, SCHED_FIFO, &sp) == -1)
        perror("monitor: SchedSet");

    cps = SYSPAGE_ENTRY(qtime)->cycles_per_sec;
    memset(&st, 0, sizeof(st));

    name_attach_t *attach = name_attach(NULL, PG_NAME_MONITOR, 0);
    if (attach == NULL) {
        perror("monitor: name_attach");
        return EXIT_FAILURE;
    }

    fprintf(stderr, "monitor: running @ prio %d, deadline %llu ms\n",
            PG_PRIO_MONITOR, PG_ALARM_DEADLINE_NS / 1000000ull);

    for (;;) {
        /* Bound the receive: silence from the sampler is itself an
         * event (sensor loss), detected here, not by a polling loop. */
        uint64_t timeout = PG_SENSOR_TIMEOUT_NS;
        TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_RECEIVE, NULL,
                     &timeout, NULL);

        pg_recv_t msg;
        int rcvid = MsgReceive(attach->chid, &msg, sizeof(msg), NULL);
        if (rcvid == -1) {
            if (errno == ETIMEDOUT)
                handle_sensor_timeout();
            continue;
        }
        if (rcvid == 0)
            continue;               /* pulse: none expected here */

        switch (msg.hdr.type) {

        case PG_TYPE_SAMPLE: {
            /* Copy, reply FIRST, then evaluate (see header comment). */
            pg_sample_msg_t sample = msg.sample;
            pg_reply_t reply;
            reply.hdr = msg.hdr;
            reply.status = EOK;
            MsgReply(rcvid, EOK, &reply, sizeof(reply));
            handle_sample(&sample);
            break;
        }

        case PG_TYPE_GET_SNAPSHOT:
            st.hdr = msg.hdr;
            st.now_cycles = ClockCycles();
            MsgReply(rcvid, EOK, &st, sizeof(st));
            break;

        case PG_TYPE_REGISTER_EVENT:
            disp_event = msg.reg.event;
            disp_rcvid = rcvid;
            disp_registered = 1;
            {
                pg_reply_t reply;
                reply.hdr = msg.hdr;
                reply.status = EOK;
                MsgReply(rcvid, EOK, &reply, sizeof(reply));
            }
            break;

        case PG_TYPE_SET_STRESS:
            /* Bookkeeping only: the sampler owns the hogs, we own the
             * snapshot field that reports them. Sent by the resmgr
             * alongside the sampler's own SET_STRESS. */
            st.stress_on = msg.ctl.on;
            {
                pg_reply_t reply;
                reply.hdr = msg.hdr;
                reply.status = EOK;
                MsgReply(rcvid, EOK, &reply, sizeof(reply));
            }
            break;

        case PG_TYPE_ACK_ALARM:
            st.alarm_acked = 1;
            {
                pg_reply_t reply;
                reply.hdr = msg.hdr;
                reply.status = EOK;
                MsgReply(rcvid, EOK, &reply, sizeof(reply));
            }
            break;

        default:
            MsgError(rcvid, ENOSYS);
            break;
        }
    }
    return EXIT_SUCCESS;
}

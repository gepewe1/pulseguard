/*
 * display.c — PulseGuard console dashboard.
 *
 * Registers a pulse with the monitor (PG_TYPE_REGISTER_EVENT) so an
 * alarm wakes it instantly via MsgDeliverEvent, and otherwise refreshes
 * at 4 Hz using TimerTimeout() to bound its receive. Each refresh pulls
 * a snapshot from the monitor and the restart counts from the watchdog,
 * then renders:
 *
 *   - current vitals, with the breached value called out
 *   - the alarm banner (name + how long it has been latched)
 *   - deadline proof: last / worst alarm latency, deadline misses
 *   - the sample-period jitter histogram
 *   - stress state and sampler restart count (the fault-demo scoreboard)
 *
 * Rendering is plain ANSI text: QEMU/TCG friendly, no graphics stack.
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

static uint64_t cps;

static int get_snapshot(int monitor_coid, pg_snapshot_t *snap)
{
    pg_hdr_t req;
    memset(&req, 0, sizeof(req));
    req.type = PG_TYPE_GET_SNAPSHOT;
    return MsgSend(monitor_coid, &req, sizeof(req),
                   snap, sizeof(*snap));
}

static void render_bar(char *buf, size_t len, uint32_t count, uint32_t max)
{
    int width = 36;
    int fill = (max > 0) ? (int)((count * (uint64_t)width) / max) : 0;
    int i = 0;
    for (; i < fill && i < width; i++)
        buf[i] = '#';
    for (; i < width && (size_t)i < len - 1; i++)
        buf[i] = ' ';
    buf[i] = '\0';
}

static void render(const pg_snapshot_t *s, const pg_status_t *w)
{
    /* Home cursor + clear: one atomic-looking repaint per refresh. */
    printf("\033[H\033[J");
    printf("================ PulseGuard — QNX 8.0 patient monitor core ================\n");

    if (s->samples_seen == 0) {
        printf("\n  waiting for first sample...\n");
    } else {
        printf("  HR %6.1f bpm    SpO2 %5.1f %%    BP %5.1f/%4.1f mmHg    Resp %4.1f /min\n",
               s->heart_rate_bpm, s->spo2_pct,
               s->sys_bp_mmhg, s->dia_bp_mmhg, s->resp_per_min);
    }

    if (s->alarm_active) {
        printf("\n  *** ALARM: %-16s %s ***\n", s->alarm_text,
               s->alarm_acked ? "(acknowledged)" : "(UNACKNOWLEDGED)");
    } else if (s->samples_seen > 0) {
        printf("\n  --- no alarm ---\n");
    }

    printf("\n  deadline: acquire->latch <= %llu ms   last alarm %llu us   worst %llu us   MISSES %u\n",
           PG_ALARM_DEADLINE_NS / 1000000ull,
           (unsigned long long)(s->last_alarm_latency_ns / 1000),
           (unsigned long long)(s->worst_alarm_latency_ns / 1000),
           s->deadline_misses);
    printf("  samples %u   alarms %u   last-sample latency %llu us\n",
           s->samples_seen, s->alarm_count,
           (unsigned long long)(s->last_latency_ns / 1000));

    uint32_t max = 0;
    for (int i = 0; i < PG_HIST_BINS; i++)
        if (s->jitter_hist[i] > max)
            max = s->jitter_hist[i];
    printf("\n  sample-period jitter |err|:\n");
    for (int i = 0; i < PG_HIST_BINS; i++) {
        char bar[40];
        char lo[16], hi[16];
        if (i == 0) snprintf(lo, sizeof(lo), "0");
        else        snprintf(lo, sizeof(lo), "%u", pg_hist_edges_us[i - 1]);
        if (i == PG_HIST_BINS - 1) snprintf(hi, sizeof(hi), "+inf");
        else        snprintf(hi, sizeof(hi), "%u", pg_hist_edges_us[i]);
        render_bar(bar, sizeof(bar), s->jitter_hist[i], max);
        printf("    %5s-%5s us |%s| %u\n", lo, hi, bar, s->jitter_hist[i]);
    }

    printf("\n  stress: %s    sampler restarts: %u    children running: %u\n",
           s->stress_on ? "ON (4 hogs @ prio 5)" : "off",
           w ? w->sampler_restarts : 0,
           w ? w->children_running : 0);
    printf("============================================================================\n");
    fflush(stdout);
}

int main(int argc, char **argv)
{
    (void)argc; (void)argv;

    struct sched_param sp;
    memset(&sp, 0, sizeof(sp));
    sp.sched_priority = PG_PRIO_DISPLAY;
    if (SchedSet(0, 0, SCHED_FIFO, &sp) == -1)
        perror("display: SchedSet");

    cps = SYSPAGE_ENTRY(qtime)->cycles_per_sec;
    (void)cps;

    /* Own channel for the monitor's alarm pulse. */
    int chid = ChannelCreate(0);
    int self_coid = ConnectAttach(0, 0, chid, _NTO_SIDE_CHANNEL, 0);
    if (chid == -1 || self_coid == -1) {
        perror("display: channel");
        return EXIT_FAILURE;
    }

    /* Wait for the monitor, then register our alarm event with it. */
    int monitor_coid = -1;
    while (monitor_coid == -1) {
        monitor_coid = name_open(PG_NAME_MONITOR, 0);
        if (monitor_coid == -1)
            sleep(1);
    }
    pg_register_msg_t reg;
    memset(&reg, 0, sizeof(reg));
    reg.hdr.type = PG_TYPE_REGISTER_EVENT;
    SIGEV_PULSE_INIT(&reg.event, self_coid, PG_PRIO_DISPLAY,
                     PG_PULSE_ALARM, 0);
    pg_reply_t reply;
    MsgSend(monitor_coid, &reg, sizeof(reg), &reply, sizeof(reply));

    int watchdog_coid = name_open(PG_NAME_WATCHDOG, 0);  /* optional */

    fprintf(stderr, "display: running @ prio %d\n", PG_PRIO_DISPLAY);

    for (;;) {
        /* Wake on the alarm pulse, or every 250 ms, whichever first. */
        uint64_t timeout = PG_DISPLAY_PERIOD_NS;
        TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_RECEIVE, NULL,
                     &timeout, NULL);
        struct _pulse pulse;
        int rcvid = MsgReceive(chid, &pulse, sizeof(pulse), NULL);
        (void)rcvid;    /* pulse or timeout: either way, repaint */

        pg_snapshot_t snap;
        if (get_snapshot(monitor_coid, &snap) == -1) {
            name_close(monitor_coid);
            monitor_coid = name_open(PG_NAME_MONITOR, 0);
            if (monitor_coid == -1)
                continue;
            /* Re-register after a monitor restart. */
            MsgSend(monitor_coid, &reg, sizeof(reg),
                    &reply, sizeof(reply));
            if (get_snapshot(monitor_coid, &snap) == -1)
                continue;
        }

        pg_status_t status;
        pg_status_t *w = NULL;
        if (watchdog_coid != -1) {
            pg_hdr_t req;
            memset(&req, 0, sizeof(req));
            req.type = PG_TYPE_GET_STATUS;
            if (MsgSend(watchdog_coid, &req, sizeof(req),
                        &status, sizeof(status)) != -1)
                w = &status;
            else {
                name_close(watchdog_coid);
                watchdog_coid = name_open(PG_NAME_WATCHDOG, 0);
            }
        }
        render(&snap, w);
    }
    return EXIT_SUCCESS;
}

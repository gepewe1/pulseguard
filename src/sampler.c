/*
 * sampler.c — PulseGuard sensor front-end (simulated).
 *
 * Runs at PG_PRIO_SAMPLER. A timer pulse every 50 ms drives the main
 * loop: generate one vital-signs sample, stamp it with ClockCycles(),
 * and MsgSend it to the monitor. A second thread serves the control
 * channel (name "pulseguard/sampler") for stress-mode on/off.
 *
 * The physiology model is deliberately boring most of the time — gentle
 * wander around a healthy baseline — with a scheduled anomaly episode
 * (tachycardia or desaturation) every ~15–35 s so the alarm path gets
 * exercised on camera.
 *
 * Stress mode: PG_STRESS_THREADS busy-loop threads at PG_PRIO_STRESS.
 * They exist to prove the alarm deadline survives a saturated machine:
 * at priority 5, SCHED_FIFO, they only ever run in idle time.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <math.h>
#include <time.h>
#include <pthread.h>
#include <sys/neutrino.h>
#include <sys/dispatch.h>
#include <sys/syspage.h>

#include "pulseguard.h"

/* ------------------------------------------------------------------ */
/* Stress hogs                                                         */
/* ------------------------------------------------------------------ */
static volatile int  hog_run = 0;
static pthread_t     hog_threads[PG_STRESS_THREADS];
static volatile double hog_sink;   /* keeps the optimiser honest */

static void *hog_thread(void *arg)
{
    (void)arg;
    double x = 1.0000001;
    while (hog_run) {
        /* Pure busy work. Never blocks, never yields: if the alarm
         * path still meets its deadline while we run, pre-emption —
         * not politeness — is what saved it. */
        for (int i = 0; i < 1000; i++)
            x *= 1.0000001;
    }
    hog_sink = x;
    return NULL;
}

static void stress_set(int on)
{
    if (on && !hog_run) {
        pthread_attr_t attr;
        struct sched_param sp;
        hog_run = 1;
        pthread_attr_init(&attr);
        pthread_attr_setinheritsched(&attr, PTHREAD_EXPLICIT_SCHED);
        pthread_attr_setschedpolicy(&attr, SCHED_FIFO);
        memset(&sp, 0, sizeof(sp));
        sp.sched_priority = PG_PRIO_STRESS;
        pthread_attr_setschedparam(&attr, &sp);
        for (int i = 0; i < PG_STRESS_THREADS; i++)
            pthread_create(&hog_threads[i], &attr, hog_thread, NULL);
        pthread_attr_destroy(&attr);
        fprintf(stderr, "sampler: stress ON (%d hogs @ prio %d)\n",
                PG_STRESS_THREADS, PG_PRIO_STRESS);
    } else if (!on && hog_run) {
        hog_run = 0;
        for (int i = 0; i < PG_STRESS_THREADS; i++)
            pthread_join(hog_threads[i], NULL);
        fprintf(stderr, "sampler: stress OFF\n");
    }
}

/* ------------------------------------------------------------------ */
/* Control channel: PG_TYPE_SET_STRESS from the resource manager.      */
/* ------------------------------------------------------------------ */
static void *control_thread(void *arg)
{
    (void)arg;
    name_attach_t *attach = name_attach(NULL, PG_NAME_SAMPLER, 0);
    if (attach == NULL) {
        perror("sampler: name_attach");
        return NULL;
    }
    for (;;) {
        pg_control_msg_t msg;
        pg_reply_t reply;
        int rcvid = MsgReceive(attach->chid, &msg, sizeof(msg), NULL);
        if (rcvid == -1)
            continue;
        if (rcvid == 0)
            continue;               /* stray pulse: not ours to serve */
        reply.hdr = msg.hdr;
        reply.status = EOK;
        if (msg.hdr.type == PG_TYPE_SET_STRESS) {
            stress_set(msg.on);
        } else {
            reply.status = ENOSYS;
        }
        MsgReply(rcvid, EOK, &reply, sizeof(reply));
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Physiology model                                                    */
/* ------------------------------------------------------------------ */
typedef struct {
    float hr, spo2, sys, dia, resp;
    double phase_s;          /* elapsed sim time, seconds */
    double anomaly_at_s;     /* when the next episode starts */
    double anomaly_end_s;    /* when it ends */
    int    anomaly_kind;     /* 0 none, 1 tachycardia, 2 desaturation */
    unsigned int seed;
} phys_t;

static float approach(float cur, float target, float k)
{
    return cur + (target - cur) * k;
}

static float noise(phys_t *p, float amp)
{
    return ((rand_r(&p->seed) % 1000) / 1000.0f - 0.5f) * 2.0f * amp;
}

static void phys_step(phys_t *p, pg_sample_msg_t *s)
{
    p->phase_s += PG_SAMPLE_PERIOD_NS / 1e9;

    /* Schedule anomaly episodes. */
    if (p->anomaly_kind == 0 && p->phase_s >= p->anomaly_at_s) {
        p->anomaly_kind = 1 + (rand_r(&p->seed) % 2);
        p->anomaly_end_s = p->phase_s + 4.0;         /* ~4 s episode */
    }
    if (p->anomaly_kind != 0 && p->phase_s >= p->anomaly_end_s) {
        p->anomaly_kind = 0;
        p->anomaly_at_s = p->phase_s + 15.0 + (rand_r(&p->seed) % 20);
    }

    /* Targets: healthy wander, or the episode's pathological pull. */
    float hr_t   = 72.0f + 4.0f * (float)sin(p->phase_s / 7.0);
    float spo2_t = 97.5f;
    float sys_t  = 118.0f + 3.0f * (float)sin(p->phase_s / 11.0);
    if (p->anomaly_kind == 1)
        hr_t = 142.0f;                               /* tachycardia */
    if (p->anomaly_kind == 2)
        spo2_t = 84.0f;                              /* desaturation */

    p->hr   = approach(p->hr,   hr_t,   0.25f) + noise(p, 0.6f);
    p->spo2 = approach(p->spo2, spo2_t, 0.25f) + noise(p, 0.3f);
    p->sys  = approach(p->sys,  sys_t,  0.20f) + noise(p, 1.2f);
    p->dia  = approach(p->dia,  p->sys * 0.66f, 0.20f) + noise(p, 0.8f);
    p->resp = approach(p->resp, 14.0f,  0.10f) + noise(p, 0.4f);

    s->heart_rate_bpm = p->hr;
    s->spo2_pct       = p->spo2;
    s->sys_bp_mmhg    = p->sys;
    s->dia_bp_mmhg    = p->dia;
    s->resp_per_min   = p->resp;
}

/* ------------------------------------------------------------------ */
/* Main: timer-pulse driven sample loop                                */
/* ------------------------------------------------------------------ */
int main(int argc, char **argv)
{
    (void)argc; (void)argv;

    /* Fixed priority for the whole process. */
    struct sched_param sp;
    memset(&sp, 0, sizeof(sp));
    sp.sched_priority = PG_PRIO_SAMPLER;
    if (SchedSet(0, 0, SCHED_FIFO, &sp) == -1)
        perror("sampler: SchedSet");

    pthread_t ctl;
    pthread_create(&ctl, NULL, control_thread, NULL);

    /* Private channel + timer pulse at the sample period. */
    int chid = ChannelCreate(0);
    int coid = ConnectAttach(0, 0, chid, _NTO_SIDE_CHANNEL, 0);
    if (chid == -1 || coid == -1) {
        perror("sampler: channel");
        return EXIT_FAILURE;
    }
    struct sigevent tick;
    SIGEV_PULSE_INIT(&tick, coid, PG_PRIO_SAMPLER, PG_PULSE_TICK, 0);
    timer_t timerid;
    if (timer_create(CLOCK_MONOTONIC, &tick, &timerid) == -1) {
        perror("sampler: timer_create");
        return EXIT_FAILURE;
    }
    struct itimerspec it;
    it.it_value.tv_sec     = 0;
    it.it_value.tv_nsec    = PG_SAMPLE_PERIOD_NS;
    it.it_interval.tv_sec  = 0;
    it.it_interval.tv_nsec = PG_SAMPLE_PERIOD_NS;
    timer_settime(timerid, 0, &it, NULL);

    phys_t phys;
    memset(&phys, 0, sizeof(phys));
    phys.hr = 72.0f; phys.spo2 = 97.5f; phys.sys = 118.0f;
    phys.dia = 78.0f; phys.resp = 14.0f;
    phys.anomaly_at_s = 10.0;      /* first episode soon, for the demo */
    phys.seed = (unsigned int)(ClockCycles() & 0xffffffffu);

    int monitor_coid = -1;
    uint32_t seq = 0;

    fprintf(stderr, "sampler: running @ prio %d, period %llu ms\n",
            PG_PRIO_SAMPLER, PG_SAMPLE_PERIOD_NS / 1000000ull);

    for (;;) {
        struct _pulse pulse;
        int rcvid = MsgReceive(chid, &pulse, sizeof(pulse), NULL);
        if (rcvid == -1)
            continue;
        if (rcvid != 0 || pulse.code != PG_PULSE_TICK)
            continue;

        pg_sample_msg_t sample;
        memset(&sample, 0, sizeof(sample));
        sample.hdr.type = PG_TYPE_SAMPLE;
        sample.seq = ++seq;
        phys_step(&phys, &sample);
        /* The deadline clock starts HERE, at acquisition. */
        sample.taken_cycles = ClockCycles();

        if (monitor_coid == -1) {
            monitor_coid = name_open(PG_NAME_MONITOR, 0);
            if (monitor_coid == -1)
                continue;           /* monitor not up yet; drop sample */
        }
        pg_reply_t reply;
        if (MsgSend(monitor_coid, &sample, sizeof(sample),
                    &reply, sizeof(reply)) == -1) {
            /* Monitor died (watchdog will restart it): re-resolve. */
            name_close(monitor_coid);
            monitor_coid = -1;
        }
    }
    return EXIT_SUCCESS;
}

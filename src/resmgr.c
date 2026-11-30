/*
 * resmgr.c — /dev/pulseguard: the monitor, as a file.
 *
 * A QNX resource manager built on the iofunc layer. Reading the device
 * returns a fresh text snapshot of vitals + alarm state (queried live
 * from the monitor on every open-and-read at offset 0). Writing accepts
 * one operator command per write:
 *
 *     echo "stress on"    > /dev/pulseguard
 *     echo "stress off"   > /dev/pulseguard
 *     echo "kill sampler" > /dev/pulseguard
 *     echo "ack"          > /dev/pulseguard
 *
 * This is the interface that makes PulseGuard scriptable: any shell,
 * logger or test harness can supervise the "device" with no client
 * library — the most QNX idiom there is.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <sys/iofunc.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>

#include "pulseguard.h"

/* Snapshot text is cached in the (single, process-wide) attr and
 * refreshed on each read that starts at offset 0. The dispatch loop
 * below is single-threaded, so no locking is needed. */
typedef struct {
    iofunc_attr_t hdr;
    char    text[1024];
    int     text_len;
    int     monitor_coid;   /* cached name_open()s, -1 = not open */
    int     sampler_coid;
    int     watchdog_coid;
} pg_attr_t;

static pg_attr_t attr;

/* ------------------------- IPC helpers --------------------------- */
static int ensure_coid(int *slot, const char *name)
{
    if (*slot == -1)
        *slot = name_open(name, 0);
    return *slot;
}

static int send_simple(int *slot, const char *name,
                       pg_hdr_t *msg, int msg_len)
{
    int coid = ensure_coid(slot, name);
    if (coid == -1)
        return -1;
    pg_reply_t reply;
    if (MsgSend(coid, msg, msg_len, &reply, sizeof(reply)) == -1) {
        name_close(coid);
        *slot = -1;
        return -1;
    }
    return 0;
}

static int fetch_snapshot(pg_snapshot_t *snap)
{
    int coid = ensure_coid(&attr.monitor_coid, PG_NAME_MONITOR);
    if (coid == -1)
        return -1;
    pg_hdr_t req;
    memset(&req, 0, sizeof(req));
    req.type = PG_TYPE_GET_SNAPSHOT;
    if (MsgSend(coid, &req, sizeof(req), snap, sizeof(*snap)) == -1) {
        name_close(attr.monitor_coid);
        attr.monitor_coid = -1;
        return -1;
    }
    return 0;
}

static void refresh_text(void)
{
    pg_snapshot_t s;
    if (fetch_snapshot(&s) == -1) {
        attr.text_len = snprintf(attr.text, sizeof(attr.text),
                                 "error=monitor unreachable\n");
        return;
    }
    attr.text_len = snprintf(attr.text, sizeof(attr.text),
        "heart_rate_bpm=%.1f\n"
        "spo2_pct=%.1f\n"
        "systolic_mmhg=%.1f\n"
        "diastolic_mmhg=%.1f\n"
        "resp_per_min=%.1f\n"
        "alarm=%s\n"
        "alarm_latency_ns=%llu\n"
        "worst_alarm_latency_ns=%llu\n"
        "deadline_misses=%u\n"
        "samples=%u\n"
        "stress=%s\n",
        s.heart_rate_bpm, s.spo2_pct, s.sys_bp_mmhg, s.dia_bp_mmhg,
        s.resp_per_min,
        s.alarm_active ? s.alarm_text : "none",
        (unsigned long long)s.last_alarm_latency_ns,
        (unsigned long long)s.worst_alarm_latency_ns,
        s.deadline_misses, s.samples_seen,
        s.stress_on ? "on" : "off");
}

/* ------------------------- io callbacks -------------------------- */
static int pg_io_read(resmgr_context_t *ctp, io_read_t *msg,
                      RESMGR_OCB_T *ocb)
{
    int status;
    if ((status = iofunc_read_verify(ctp, msg, ocb, NULL)) != EOK)
        return status;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE)
        return ENOSYS;
    if (msg->i.nbytes == 0) {
        _IO_SET_READ_NBYTES(ctp, 0);
        return _RESMGR_NPARTS(0);
    }
    if (ocb->offset == 0)
        refresh_text();

    int avail = attr.text_len - (int)ocb->offset;
    if (avail <= 0) {
        _IO_SET_READ_NBYTES(ctp, 0);
        return _RESMGR_NPARTS(0);
    }
    int n = (msg->i.nbytes < (uint32_t)avail) ? (int)msg->i.nbytes : avail;
    SETIOV(ctp->iov, attr.text + ocb->offset, n);
    _IO_SET_READ_NBYTES(ctp, n);
    ocb->offset += n;
    return _RESMGR_NPARTS(1);
}

static int pg_io_write(resmgr_context_t *ctp, io_write_t *msg,
                       RESMGR_OCB_T *ocb)
{
    int status;
    if ((status = iofunc_write_verify(ctp, msg, ocb, NULL)) != EOK)
        return status;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE)
        return ENOSYS;

    char cmd[64];
    int n = resmgr_msgread(ctp, cmd, sizeof(cmd) - 1, sizeof(msg->i));
    if (n <= 0)
        return EINVAL;
    cmd[n] = '\0';
    while (n > 0 && (cmd[n - 1] == '\n' || cmd[n - 1] == '\r'))
        cmd[--n] = '\0';

    int rc = EOK;
    if (strcmp(cmd, "stress on") == 0 || strcmp(cmd, "stress off") == 0) {
        int on = (strcmp(cmd, "stress on") == 0);
        pg_control_msg_t ctl;
        memset(&ctl, 0, sizeof(ctl));
        ctl.hdr.type = PG_TYPE_SET_STRESS;
        ctl.on = on;
        if (send_simple(&attr.sampler_coid, PG_NAME_SAMPLER,
                        &ctl.hdr, sizeof(ctl)) == -1)
            rc = ENXIO;
        else /* keep the monitor's snapshot truthful too */
            send_simple(&attr.monitor_coid, PG_NAME_MONITOR,
                        &ctl.hdr, sizeof(ctl));
    } else if (strcmp(cmd, "kill sampler") == 0) {
        pg_hdr_t req;
        memset(&req, 0, sizeof(req));
        req.type = PG_TYPE_KILL_SAMPLER;
        if (send_simple(&attr.watchdog_coid, PG_NAME_WATCHDOG,
                        &req, sizeof(req)) == -1)
            rc = ENXIO;
    } else if (strcmp(cmd, "ack") == 0) {
        pg_hdr_t req;
        memset(&req, 0, sizeof(req));
        req.type = PG_TYPE_ACK_ALARM;
        if (send_simple(&attr.monitor_coid, PG_NAME_MONITOR,
                        &req, sizeof(req)) == -1)
            rc = ENXIO;
    } else {
        rc = EINVAL;
    }

    if (rc != EOK)
        return rc;
    _IO_SET_WRITE_NBYTES(ctp, msg->i.nbytes);
    return _RESMGR_NPARTS(0);
}

/* ------------------------- main ---------------------------------- */
int main(int argc, char **argv)
{
    (void)argc; (void)argv;

    struct sched_param sp;
    memset(&sp, 0, sizeof(sp));
    sp.sched_priority = PG_PRIO_RESMGR;
    if (SchedSet(0, 0, SCHED_FIFO, &sp) == -1)
        perror("resmgr: SchedSet");

    dispatch_t *dpp = dispatch_create();
    if (dpp == NULL) {
        perror("resmgr: dispatch_create");
        return EXIT_FAILURE;
    }

    resmgr_attr_t resmgr_attr;
    memset(&resmgr_attr, 0, sizeof(resmgr_attr));
    resmgr_attr.nparts_max = 1;
    resmgr_attr.msg_max_size = 2048;

    static resmgr_connect_funcs_t connect_funcs;
    static resmgr_io_funcs_t io_funcs;
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &connect_funcs,
                     _RESMGR_IO_NFUNCS, &io_funcs);
    io_funcs.read  = pg_io_read;
    io_funcs.write = pg_io_write;

    memset(&attr, 0, sizeof(attr));
    attr.monitor_coid = attr.sampler_coid = attr.watchdog_coid = -1;
    iofunc_attr_init(&attr.hdr, S_IFCHR | 0666, 0, 0);

    if (resmgr_attach(dpp, &resmgr_attr, PG_DEV_PATH, _FTYPE_ANY, 0,
                      &connect_funcs, &io_funcs, &attr.hdr) == -1) {
        perror("resmgr: resmgr_attach " PG_DEV_PATH);
        return EXIT_FAILURE;
    }

    fprintf(stderr, "resmgr: %s ready @ prio %d\n",
            PG_DEV_PATH, PG_PRIO_RESMGR);

    dispatch_context_t *ctp = dispatch_context_alloc(dpp);
    for (;;) {
        if (dispatch_block(ctp) == NULL)
            continue;
        dispatch_handler(ctp);
    }
    return EXIT_SUCCESS;
}

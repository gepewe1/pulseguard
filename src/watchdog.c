/*
 * watchdog.c — PulseGuard supervisor and entry point.
 *
 * Spawns the four worker processes in dependency order
 * (monitor -> resmgr -> display -> sampler), then spends its life in
 * waitpid(): any child that exits is logged and respawned, and a
 * per-role restart counter is incremented. A status thread serves
 * PG_TYPE_GET_STATUS (restart counts, for the display) and
 * PG_TYPE_KILL_SAMPLER (the scripted fault for the demo: the resmgr
 * forwards it here when the operator writes "kill sampler" to
 * /dev/pulseguard).
 *
 * This is the microkernel pitch in one file: components are expected
 * to die; the system is designed so that their death is a logged,
 * bounded, recoverable event — never a silent one.
 *
 * Children are found via PATH (the launcher script puts the install
 * directory on PATH). Each child sets its own SCHED_FIFO priority at
 * startup, so the watchdog needs no privilege beyond spawning.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <time.h>
#include <unistd.h>
#include <signal.h>
#include <spawn.h>
#include <pthread.h>
#include <sys/wait.h>
#include <sys/neutrino.h>
#include <sys/dispatch.h>

#include "pulseguard.h"

typedef struct {
    const char *file;        /* executable name (PATH lookup) */
    const char *label;
    pid_t       pid;         /* -1 if not currently running */
    uint32_t    restarts;
} child_t;

/* Spawn order matters: monitor first (everyone connects to it),
 * sampler last (it is the one allowed to be absent). */
static child_t children[] = {
    { "pulseguard-monitor", "monitor", -1, 0 },
    { "pulseguard-resmgr",  "resmgr",  -1, 0 },
    { "pulseguard-display", "display", -1, 0 },
    { "pulseguard-sampler", "sampler", -1, 0 },
};
#define NCHILDREN (sizeof(children) / sizeof(children[0]))
#define IDX_SAMPLER 3

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

static void spawn_child(child_t *c)
{
    pid_t pid = spawnlp(P_NOWAIT, c->file, c->file, NULL);
    if (pid == -1) {
        fprintf(stderr, "watchdog: spawn %s failed: %s\n",
                c->file, strerror(errno));
        c->pid = -1;
        return;
    }
    c->pid = pid;
    fprintf(stderr, "watchdog: %s running as pid %d\n",
            c->label, (int)pid);
}

static child_t *find_by_pid(pid_t pid)
{
    for (size_t i = 0; i < NCHILDREN; i++)
        if (children[i].pid == pid)
            return &children[i];
    return NULL;
}

/* ------------------------- status thread ------------------------- */
static void *status_thread(void *arg)
{
    (void)arg;
    name_attach_t *attach = name_attach(NULL, PG_NAME_WATCHDOG, 0);
    if (attach == NULL) {
        perror("watchdog: name_attach");
        return NULL;
    }
    for (;;) {
        pg_hdr_t msg;
        int rcvid = MsgReceive(attach->chid, &msg, sizeof(msg), NULL);
        if (rcvid <= 0)
            continue;

        if (msg.type == PG_TYPE_GET_STATUS) {
            pg_status_t st;
            memset(&st, 0, sizeof(st));
            st.hdr = msg;
            pthread_mutex_lock(&lock);
            st.monitor_restarts = children[0].restarts;
            st.resmgr_restarts  = children[1].restarts;
            st.display_restarts = children[2].restarts;
            st.sampler_restarts = children[IDX_SAMPLER].restarts;
            st.children_running = 0;
            for (size_t i = 0; i < NCHILDREN; i++)
                if (children[i].pid != -1)
                    st.children_running++;
            pthread_mutex_unlock(&lock);
            MsgReply(rcvid, EOK, &st, sizeof(st));
        } else if (msg.type == PG_TYPE_KILL_SAMPLER) {
            pg_reply_t reply;
            reply.hdr = msg;
            reply.status = EOK;
            pthread_mutex_lock(&lock);
            pid_t pid = children[IDX_SAMPLER].pid;
            pthread_mutex_unlock(&lock);
            if (pid > 0)
                kill(pid, SIGKILL);   /* waitpid() below does the rest */
            MsgReply(rcvid, EOK, &reply, sizeof(reply));
        } else {
            MsgError(rcvid, ENOSYS);
        }
    }
    return NULL;
}

/* ------------------------- main ---------------------------------- */
int main(int argc, char **argv)
{
    (void)argc; (void)argv;

    struct sched_param sp;
    memset(&sp, 0, sizeof(sp));
    sp.sched_priority = PG_PRIO_WATCHDOG;
    if (SchedSet(0, 0, SCHED_FIFO, &sp) == -1)
        perror("watchdog: SchedSet");

    pthread_t status;
    pthread_create(&status, NULL, status_thread, NULL);

    pthread_mutex_lock(&lock);
    for (size_t i = 0; i < NCHILDREN; i++) {
        spawn_child(&children[i]);
        /* Give each process a moment to register its name before a
         * dependent starts looking for it. */
        struct timespec ts = { 0, 200 * 1000 * 1000 };
        nanosleep(&ts, NULL);
    }
    pthread_mutex_unlock(&lock);

    fprintf(stderr, "watchdog: supervising %zu children @ prio %d\n",
            NCHILDREN, PG_PRIO_WATCHDOG);

    for (;;) {
        int wstatus;
        pid_t pid = waitpid(-1, &wstatus, 0);
        if (pid == -1)
            continue;

        pthread_mutex_lock(&lock);
        child_t *c = find_by_pid(pid);
        if (c != NULL) {
            fprintf(stderr,
                    "watchdog: %s (pid %d) exited, status %d — restarting\n",
                    c->label, (int)pid, wstatus);
            c->pid = -1;
            c->restarts++;
            /* Brief delay: a child dying in a tight loop must not
             * become a fork bomb with good intentions. */
            struct timespec ts = { 0, 500 * 1000 * 1000 };
            nanosleep(&ts, NULL);
            spawn_child(c);
        }
        pthread_mutex_unlock(&lock);
    }
    return EXIT_SUCCESS;
}

/* wheelsim: simulated wheel-speed and brake sensor, a separate QNX process.
 * Runs a 10 Hz periodic loop at SCHED_FIFO priority and sends each sample to ecud with MsgSend().
 * If this process dies, ecud notices the missing samples and raises DTC C12300 ("signal lost"). */
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>
#include <time.h>
#include <unistd.h>

#include "ecu_msg.h"

#define PERIOD_NS 100000000L /* 100 ms */
#define LATE_NS 20000000L    /* a wake-up more than 20 ms late counts as a deadline miss */

static void add_ns(struct timespec *t, long ns) {
    t->tv_nsec += ns;
    while (t->tv_nsec >= 1000000000L) {
        t->tv_nsec -= 1000000000L;
        t->tv_sec++;
    }
}

static long diff_ns(const struct timespec *a, const struct timespec *b) {
    return (a->tv_sec - b->tv_sec) * 1000000000L + (a->tv_nsec - b->tv_nsec);
}

int main(int argc, char **argv) {
    int prio = argc > 1 ? atoi(argv[1]) : 30;
    struct sched_param sp = {.sched_priority = prio};
    if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp) != EOK)
        fprintf(stderr, "wheelsim: could not set FIFO priority %d, running at default\n", prio);

    int coid = -1;
    ecu_sample_msg m;
    memset(&m, 0, sizeof m);
    m.type = ECU_MSG_SAMPLE;
    m.pid = getpid();

    struct timespec start, next, now;
    clock_gettime(CLOCK_MONOTONIC, &start);
    next = start;
    fprintf(stderr, "wheelsim: pid %d, 10 Hz at FIFO priority %d\n", m.pid, prio);

    for (;;) {
        add_ns(&next, PERIOD_NS);
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (diff_ns(&now, &next) > LATE_NS) m.deadline_misses++;

        double s = (double)diff_ns(&now, &start) / 1e9;
        double kmh = 50.0 + 20.0 * sin(s / 4.0);
        m.wheel_kmh_x100 = (uint16_t)(kmh * 100.0);
        m.brake_on = sin(s / 4.0) < -0.5;
        m.seq++;

        if (coid < 0) {
            coid = name_open(ECU_VEHICLE_NAME, 0);
            if (coid < 0) continue; /* ecud not up yet; keep sampling */
        }
        if (MsgSend(coid, &m, sizeof m, NULL, 0) < 0) {
            name_close(coid);
            coid = -1;
        }
    }
}

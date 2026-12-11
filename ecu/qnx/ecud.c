/* ecud: the diagnostic ECU on QNX 8.0.
 *
 * Threads in this process:
 *   main      DoIP over TCP+UDP port 13400 (ISO 13400-2) feeding the UDS core (ISO 14229-1)
 *   vehicle   name_attach("ecu-vehicle") channel; receives sensor samples from wheelsim via MsgReceive()
 *   resmgr    resource manager at /dev/ecu/dtc: `cat /dev/ecu/dtc` prints the fault memory
 *
 * ecud also supervises wheelsim (a separate process): it spawns it, and UDS routine 0x0201 restarts it.
 * If wheelsim stops sending (crash, `slay wheelsim`, or routine 0x0202), the wheel-speed DTC C12300 matures. */
/* sys/iofunc.h must come before sys/dispatch.h so RESMGR_OCB_T is iofunc_ocb_t */
#include <sys/iofunc.h>
#include <sys/dispatch.h>
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <limits.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/neutrino.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "doip.h"
#include "dtc.h"
#include "ecu_msg.h"
#include "uds.h"

#define MAX_CONN 4
#define DTC_WHEEL 0xC12300u
#define DTC_BRAKE 0x500100u
#define SAMPLE_TIMEOUT_MS 500

typedef struct {
    int fd;
    doip_conn conn;
    uint8_t buf[DOIP_HDR_LEN + DOIP_MAX_PAYLOAD];
    size_t len;
} client;

typedef struct {
    uint16_t wheel_kmh_x100;
    uint8_t brake_on;
    uint32_t deadline_misses;
    uint32_t samples;
    uint64_t last_ms;
    char workshop[16];
    size_t workshop_len;
} vehicle;

static pthread_mutex_t L = PTHREAD_MUTEX_INITIALIZER; /* guards V, D, U */
static vehicle V;
static dtc_store D;
static uds_ecu U;
static const doip_entity ENT = {0x1001, "WQNXDEMO000000001", {0x02, 0x00, 0x00, 0x00, 0x10, 0x01}, {0}};
static char sim_path[PATH_MAX];
static pid_t sim_pid = -1;
static uint64_t start_ms;

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static bool signal_lost(uint64_t t) { return V.samples == 0 ? t - start_ms > SAMPLE_TIMEOUT_MS * 4 : t - V.last_ms > SAMPLE_TIMEOUT_MS; }

/* ---------------- wheelsim supervision ---------------- */

static void sim_start(void) {
    char prio[] = "30";
    char *args[] = {sim_path, prio, NULL};
    pid_t pid;
    if (posix_spawn(&pid, sim_path, NULL, NULL, args, NULL) == 0) {
        sim_pid = pid;
        fprintf(stderr, "ecud: started wheelsim pid %d\n", pid);
    } else {
        fprintf(stderr, "ecud: cannot spawn %s: %s\n", sim_path, strerror(errno));
    }
}

static void sim_stop(void) {
    if (sim_pid > 0) {
        kill(sim_pid, SIGKILL);
        waitpid(sim_pid, NULL, 0);
        fprintf(stderr, "ecud: stopped wheelsim pid %d\n", sim_pid);
    }
    sim_pid = -1;
}

/* ---------------- UDS hooks ---------------- */

static int read_did(void *ctx, uint16_t did, uint8_t *out, size_t cap) {
    (void)ctx;
    switch (did) {
    case 0xF190: memcpy(out, ENT.vin, 17); return 17;
    case 0xF195: memcpy(out, "WRE-0.2.0-qnx", 13); return 13;
    case 0x0100:
        if (signal_lost(now_ms())) return -1;
        out[0] = (uint8_t)(V.wheel_kmh_x100 >> 8);
        out[1] = (uint8_t)V.wheel_kmh_x100;
        return 2;
    case 0x0101: out[0] = V.brake_on; return 1;
    case 0x0102:
        out[0] = (uint8_t)(V.deadline_misses >> 24);
        out[1] = (uint8_t)(V.deadline_misses >> 16);
        out[2] = (uint8_t)(V.deadline_misses >> 8);
        out[3] = (uint8_t)V.deadline_misses;
        return 4;
    case 0x0200:
        if (cap < V.workshop_len) return -1;
        memcpy(out, V.workshop, V.workshop_len);
        return (int)V.workshop_len;
    default: return -1;
    }
}

static int write_did(void *ctx, uint16_t did, const uint8_t *data, size_t n, bool unlocked) {
    (void)ctx;
    if (did != 0x0200) return NRC_OUT_OF_RANGE;
    if (!unlocked) return NRC_SECURITY_DENIED;
    if (n > sizeof V.workshop) return NRC_BAD_LENGTH;
    memcpy(V.workshop, data, n);
    V.workshop_len = n;
    return 0;
}

static int routine(void *ctx, uint8_t sub, uint16_t rid, const uint8_t *in, size_t n, bool unlocked, uint8_t *out,
                   size_t cap) {
    (void)ctx, (void)in, (void)n, (void)cap;
    if (sub != 0x01) return -NRC_SUBFUNCTION_NOT_SUPPORTED;
    switch (rid) {
    case 0xFF00: out[0] = signal_lost(now_ms()) ? 0x01 : 0x00; return 1; /* self-test */
    case 0x0201: /* restart the wheel-speed process */
        if (!unlocked) return -NRC_SECURITY_DENIED;
        sim_stop();
        sim_start();
        out[0] = 0x00;
        return 1;
    case 0x0202: /* demo: kill the sensor process to show fault detection */
        sim_stop();
        out[0] = 0x00;
        return 1;
    default: return -NRC_OUT_OF_RANGE;
    }
}

static void reset(void *ctx, uint8_t type) {
    (void)ctx;
    fprintf(stderr, "ecud: ECU reset 0x%02x (new operation cycle)\n", type);
    dtc_operation_cycle(&D);
}

static uint32_t random32(void *ctx) { /* security-access seeds come from the kernel's random source */
    (void)ctx;
    uint32_t r = 0;
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd >= 0) {
        if (read(fd, &r, sizeof r) != (ssize_t)sizeof r) r = 0;
        close(fd);
    }
    return r ? r : (uint32_t)now_ms() * 2654435761u;
}

static size_t diag(void *ctx, uint16_t sa, const uint8_t *req, size_t n, uint8_t *resp, size_t cap) {
    (void)ctx, (void)sa;
    pthread_mutex_lock(&L);
    size_t k = uds_handle(&U, req, n, resp, cap, now_ms());
    pthread_mutex_unlock(&L);
    return k;
}

/* ---------------- vehicle channel (message passing) ---------------- */

static void *vehicle_thread(void *arg) {
    name_attach_t *att = arg;
    for (;;) {
        union {
            struct _pulse pulse;
            uint16_t type;
            ecu_sample_msg sample;
        } msg;
        int rcvid = MsgReceive(att->chid, &msg, sizeof msg, NULL);
        if (rcvid < 0) continue;
        if (rcvid == 0) { /* pulse: a client went away */
            if (msg.pulse.code == _PULSE_CODE_DISCONNECT) ConnectDetach(msg.pulse.scoid);
            continue;
        }
        if (msg.type == _IO_CONNECT) { /* name_open() handshake */
            MsgReply(rcvid, EOK, NULL, 0);
            continue;
        }
        if (msg.type != ECU_MSG_SAMPLE) {
            MsgError(rcvid, ENOSYS);
            continue;
        }
        pthread_mutex_lock(&L);
        V.wheel_kmh_x100 = msg.sample.wheel_kmh_x100;
        V.brake_on = msg.sample.brake_on;
        V.deadline_misses = msg.sample.deadline_misses;
        V.samples++;
        V.last_ms = now_ms();
        pthread_mutex_unlock(&L);
        MsgReply(rcvid, EOK, NULL, 0);
    }
    return NULL;
}

/* ---------------- /dev/ecu/dtc resource manager ---------------- */

static size_t render_dtcs(char *buf, size_t cap) {
    pthread_mutex_lock(&L);
    uint64_t t = now_ms();
    size_t n = (size_t)snprintf(buf, cap,
                                "ECU %s  DoIP 0x%04X  wheelsim pid %d  samples %u  %s\n"
                                "DTC     STATUS  OCC  NAME\n",
                                ENT.vin, ENT.logical_addr, (int)sim_pid, V.samples,
                                signal_lost(t) ? "SIGNAL LOST" : "signal ok");
    for (size_t i = 0; i < D.n && n < cap; i++) {
        const dtc_entry *e = &D.e[i];
        const char *st = (e->status & DTC_CDTC) ? "CONFIRMED" : (e->status & DTC_PDTC) ? "PENDING" : "ok";
        n += (size_t)snprintf(buf + n, cap - n, "%06X  0x%02X    %3u  %-34s %s\n", e->code, e->status,
                              e->occurrences, e->name, st);
    }
    pthread_mutex_unlock(&L);
    return n < cap ? n : cap - 1;
}

static int io_read(resmgr_context_t *ctp, io_read_t *msg, RESMGR_OCB_T *ocb) {
    int st = iofunc_read_verify(ctp, msg, ocb, NULL);
    if (st != EOK) return st;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) return ENOSYS;
    static char buf[2048]; /* only the single resmgr thread uses this */
    size_t len = render_dtcs(buf, sizeof buf);
    size_t off = (size_t)ocb->offset, nb = 0;
    if (off < len) {
        nb = len - off;
        if (nb > msg->i.nbytes) nb = msg->i.nbytes;
    }
    ocb->offset += (off_t)nb;
    MsgReply(ctp->rcvid, (long)nb, buf + off, nb);
    return _RESMGR_NOREPLY;
}

static void *resmgr_thread(void *arg) {
    (void)arg;
    static resmgr_connect_funcs_t cf;
    static resmgr_io_funcs_t iof;
    static iofunc_attr_t attr;
    dispatch_t *dpp = dispatch_create();
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &cf, _RESMGR_IO_NFUNCS, &iof);
    iof.read = io_read;
    iofunc_attr_init(&attr, S_IFNAM | 0444, NULL, NULL);
    if (!dpp || resmgr_attach(dpp, NULL, "/dev/ecu/dtc", _FTYPE_ANY, 0, &cf, &iof, &attr) < 0) {
        perror("ecud: resmgr_attach /dev/ecu/dtc");
        return NULL;
    }
    dispatch_context_t *ctp = dispatch_context_alloc(dpp);
    fprintf(stderr, "ecud: fault memory at /dev/ecu/dtc\n");
    for (;;) {
        if (dispatch_block(ctp)) dispatch_handler(ctp);
    }
    return NULL;
}

/* ---------------- DoIP sockets ---------------- */

static int listen_on(int type, uint16_t port) {
    int fd = socket(AF_INET, type, 0);
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (type == SOCK_DGRAM) setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &one, sizeof one);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(fd, (struct sockaddr *)&a, sizeof a) < 0 || (type == SOCK_STREAM && listen(fd, 4) < 0)) {
        perror("ecud: bind/listen");
        exit(1);
    }
    return fd;
}

static void drop(client *c) {
    close(c->fd);
    c->fd = -1;
    c->len = 0;
}

static void pump(client *c) {
    uint8_t out[DOIP_HDR_LEN * 2 + DOIP_MAX_PAYLOAD + 64];
    while (c->fd >= 0 && c->len >= DOIP_HDR_LEN) {
        doip_header h;
        int rc = doip_parse_header(c->buf, c->len, &h);
        bool oversize = rc == DOIP_NACK_TOO_LARGE + 1;
        bool broken = rc == DOIP_NACK_PATTERN + 1;
        size_t total = (oversize || broken) ? DOIP_HDR_LEN : DOIP_HDR_LEN + h.len;
        if (c->len < total) return;
        bool close_after;
        size_t k = doip_handle(&c->conn, c->buf, total, out, sizeof out, &close_after, diag, NULL);
        if (k && send(c->fd, out, k, 0) < 0) close_after = true;
        if (close_after || oversize) {
            drop(c);
            return;
        }
        memmove(c->buf, c->buf + total, c->len - total);
        c->len -= total;
    }
}

int main(int argc, char **argv) {
    uint16_t port = argc > 1 ? (uint16_t)atoi(argv[1]) : DOIP_PORT;
    char self[PATH_MAX];
    snprintf(self, sizeof self, "%s", argv[0]);
    snprintf(sim_path, sizeof sim_path, "%s/wheelsim", dirname(self));
    signal(SIGPIPE, SIG_IGN);
    signal(SIGCHLD, SIG_IGN); /* reap wheelsim automatically if it dies on its own */

    start_ms = now_ms();
    dtc_init(&D);
    dtc_register(&D, DTC_WHEEL, "Wheel speed sensor signal lost");
    dtc_register(&D, DTC_BRAKE, "Brake light task deadline miss");
    uds_hooks hooks = {read_did, write_did, routine, reset, random32, NULL};
    uds_init(&U, &D, &hooks);

    name_attach_t *att = name_attach(NULL, ECU_VEHICLE_NAME, 0);
    if (!att) {
        perror("ecud: name_attach");
        return 1;
    }
    pthread_t th;
    pthread_create(&th, NULL, vehicle_thread, att);
    pthread_create(&th, NULL, resmgr_thread, NULL);
    sim_start();

    int tcp = listen_on(SOCK_STREAM, port), udp = listen_on(SOCK_DGRAM, port);
    client cl[MAX_CONN];
    for (int i = 0; i < MAX_CONN; i++) cl[i].fd = -1;
    fprintf(stderr, "ecud: DoIP entity 0x%04x VIN %s on tcp/udp %u\n", ENT.logical_addr, ENT.vin, port);

    uint64_t next_tick = now_ms();
    uint32_t last_misses = 0;
    for (;;) {
        struct pollfd p[2 + MAX_CONN];
        int np = 0;
        p[np++] = (struct pollfd){tcp, POLLIN, 0};
        p[np++] = (struct pollfd){udp, POLLIN, 0};
        for (int i = 0; i < MAX_CONN; i++) p[np++] = (struct pollfd){cl[i].fd, POLLIN, 0};
        if (poll(p, (nfds_t)np, 100) < 0 && errno != EINTR) break;

        uint64_t t = now_ms();
        if (t >= next_tick) { /* 10 Hz monitor: feed the DTC debounce from what the sensor process sent */
            pthread_mutex_lock(&L);
            dtc_report(&D, DTC_WHEEL, signal_lost(t));
            dtc_report(&D, DTC_BRAKE, V.deadline_misses != last_misses);
            last_misses = V.deadline_misses;
            uds_tick(&U, t);
            pthread_mutex_unlock(&L);
            next_tick = t + 100;
        }
        if (p[0].revents & POLLIN) {
            int fd = accept(tcp, NULL, NULL);
            int slot = -1;
            for (int i = 0; i < MAX_CONN; i++)
                if (cl[i].fd < 0) slot = i;
            if (fd >= 0 && slot >= 0) {
                cl[slot].fd = fd;
                cl[slot].len = 0;
                doip_conn_init(&cl[slot].conn, &ENT);
            } else if (fd >= 0) {
                close(fd);
            }
        }
        if (p[1].revents & POLLIN) {
            uint8_t in[512], out[128];
            struct sockaddr_in from;
            socklen_t fl = sizeof from;
            ssize_t r = recvfrom(udp, in, sizeof in, 0, (struct sockaddr *)&from, &fl);
            if (r > 0) {
                size_t k = doip_handle_udp(&ENT, in, (size_t)r, out, sizeof out);
                if (k) sendto(udp, out, k, 0, (struct sockaddr *)&from, fl);
            }
        }
        for (int i = 0; i < MAX_CONN; i++) {
            if (cl[i].fd < 0 || !(p[2 + i].revents & (POLLIN | POLLHUP | POLLERR))) continue;
            ssize_t r = recv(cl[i].fd, cl[i].buf + cl[i].len, sizeof cl[i].buf - cl[i].len, 0);
            if (r <= 0) {
                drop(&cl[i]);
                continue;
            }
            cl[i].len += (size_t)r;
            pump(&cl[i]);
        }
    }
    return 0;
}

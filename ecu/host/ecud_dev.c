/* Single-process development server: DoIP over TCP+UDP with the UDS core and a small vehicle simulation.
 * Runs on macOS/Linux so the host tester can be built before the QNX image exists.
 * On QNX the same core is split into separate processes (doipd, udsd, dtcmgr, sims). */
#include <arpa/inet.h>
#include <errno.h>
#include <math.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "doip.h"
#include "dtc.h"
#include "uds.h"

#define MAX_CONN 4
#define DTC_WHEEL 0xC12300u
#define DTC_BRAKE 0x500100u

typedef struct {
    int fd;
    doip_conn conn;
    uint8_t buf[DOIP_HDR_LEN + DOIP_MAX_PAYLOAD];
    size_t len;
} client;

typedef struct {
    double wheel_kmh;
    bool sensor_fault;
    uint8_t brake_on;
    uint32_t deadline_misses;
    char workshop[16];
    size_t workshop_len;
    uint64_t start_ms;
} vehicle;

static vehicle V;
static dtc_store D;
static uds_ecu U;
static const doip_entity ENT = {0x1001, "WQNXDEMO000000001", {0x02, 0x00, 0x00, 0x00, 0x10, 0x01}, {0}};

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static int read_did(void *ctx, uint16_t did, uint8_t *out, size_t cap) {
    (void)ctx;
    switch (did) {
    case 0xF190: memcpy(out, ENT.vin, 17); return 17;
    case 0xF195: memcpy(out, "WRE-0.1.0", 9); return 9;
    case 0x0100: { /* wheel speed, 0.01 km/h */
        if (V.sensor_fault) return -1;
        uint16_t v = (uint16_t)(V.wheel_kmh * 100.0);
        out[0] = (uint8_t)(v >> 8);
        out[1] = (uint8_t)v;
        return 2;
    }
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
    case 0xFF00: /* self-test: 0x00 pass, 0x01 fail */
        out[0] = V.sensor_fault ? 0x01 : 0x00;
        return 1;
    case 0x0201: /* restart wheel-speed component */
        if (!unlocked) return -NRC_SECURITY_DENIED;
        V.sensor_fault = false;
        out[0] = 0x00;
        return 1;
    case 0x0202: /* dev build only: inject a sensor fault */
        V.sensor_fault = true;
        out[0] = 0x00;
        return 1;
    default: return -NRC_OUT_OF_RANGE;
    }
}

static void reset(void *ctx, uint8_t type) {
    (void)ctx;
    fprintf(stderr, "ecud-dev: ECU reset 0x%02x (new operation cycle)\n", type);
    dtc_operation_cycle(&D);
}

static uint32_t random32(void *ctx) {
    (void)ctx;
    return arc4random();
}

static size_t diag(void *ctx, uint16_t sa, const uint8_t *req, size_t n, uint8_t *resp, size_t cap) {
    (void)ctx, (void)sa;
    return uds_handle(&U, req, n, resp, cap, now_ms());
}

static void simulate(uint64_t t) {
    double s = (double)(t - V.start_ms) / 1000.0;
    V.wheel_kmh = 50.0 + 20.0 * sin(s / 4.0);
    V.brake_on = sin(s / 4.0) < -0.5;
    dtc_report(&D, DTC_WHEEL, V.sensor_fault);
    dtc_report(&D, DTC_BRAKE, false);
}

static int listen_on(int type, uint16_t port) {
    int fd = socket(AF_INET, type, 0);
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (type == SOCK_DGRAM) setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &one, sizeof one);
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(fd, (struct sockaddr *)&a, sizeof a) < 0 || (type == SOCK_STREAM && listen(fd, 4) < 0)) {
        perror("bind/listen");
        exit(1);
    }
    return fd;
}

static void drop(client *c) {
    close(c->fd);
    c->fd = -1;
    c->len = 0;
}

/* Feed buffered bytes through the DoIP state machine, one complete message at a time. */
static void pump(client *c) {
    uint8_t out[DOIP_HDR_LEN * 2 + DOIP_MAX_PAYLOAD + 64];
    while (c->fd >= 0 && c->len >= DOIP_HDR_LEN) {
        doip_header h;
        int rc = doip_parse_header(c->buf, c->len, &h);
        bool oversize = rc == DOIP_NACK_TOO_LARGE + 1;
        bool broken = rc == DOIP_NACK_PATTERN + 1;
        size_t total = (oversize || broken) ? DOIP_HDR_LEN : DOIP_HDR_LEN + h.len;
        if (c->len < total) return; /* wait for the rest of the body */
        bool close_after;
        size_t k = doip_handle(&c->conn, c->buf, total, out, sizeof out, &close_after, diag, NULL);
        if (k && send(c->fd, out, k, 0) < 0) close_after = true;
        if (close_after || oversize) { /* an oversize body can't be skipped safely */
            drop(c);
            return;
        }
        memmove(c->buf, c->buf + total, c->len - total);
        c->len -= total;
    }
}

int main(int argc, char **argv) {
    uint16_t port = argc > 1 ? (uint16_t)atoi(argv[1]) : DOIP_PORT;
    signal(SIGPIPE, SIG_IGN);
    V.start_ms = now_ms();
    dtc_init(&D);
    dtc_register(&D, DTC_WHEEL, "Wheel speed sensor signal lost");
    dtc_register(&D, DTC_BRAKE, "Brake light task deadline miss");
    uds_hooks hooks = {read_did, write_did, routine, reset, random32, NULL};
    uds_init(&U, &D, &hooks);

    int tcp = listen_on(SOCK_STREAM, port), udp = listen_on(SOCK_DGRAM, port);
    client cl[MAX_CONN];
    for (int i = 0; i < MAX_CONN; i++) cl[i].fd = -1;
    fprintf(stderr, "ecud-dev: DoIP entity 0x%04x VIN %s on tcp/udp %u\n", ENT.logical_addr, ENT.vin, port);

    uint64_t next_sim = now_ms();
    for (;;) {
        struct pollfd p[2 + MAX_CONN];
        int np = 0;
        p[np++] = (struct pollfd){tcp, POLLIN, 0};
        p[np++] = (struct pollfd){udp, POLLIN, 0};
        for (int i = 0; i < MAX_CONN; i++) p[np++] = (struct pollfd){cl[i].fd, POLLIN, 0};
        if (poll(p, (nfds_t)np, 100) < 0 && errno != EINTR) break;

        uint64_t t = now_ms();
        if (t >= next_sim) {
            simulate(t);
            uds_tick(&U, t);
            next_sim = t + 100;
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

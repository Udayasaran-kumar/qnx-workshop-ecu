/* Unit tests for the protocol core. Plain C, no framework: runs on macOS, Linux and QNX. */
#include <stdio.h>
#include <string.h>

#include "doip.h"
#include "dtc.h"
#include "uds.h"

static int failures, checks;
#define CHECK(cond)                                                                \
    do {                                                                           \
        checks++;                                                                  \
        if (!(cond)) {                                                             \
            failures++;                                                            \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
        }                                                                          \
    } while (0)

#define BYTES(...) ((const uint8_t[]){__VA_ARGS__}), sizeof((const uint8_t[]){__VA_ARGS__})

/* ---------- DTC ---------- */

static void test_dtc_debounce_and_aging(void) {
    dtc_store s;
    dtc_init(&s);
    CHECK(dtc_register(&s, 0xC12300, "wheel speed sensor lost") == 0);
    CHECK(dtc_register(&s, 0xC12300, "dup") == -1);
    dtc_entry *e = dtc_find(&s, 0xC12300);
    CHECK(e->status == (DTC_TNCSLC | DTC_TNCTOC));

    dtc_report(&s, 0xC12300, true);
    dtc_report(&s, 0xC12300, true);
    CHECK(!(e->status & DTC_TF)); /* not yet qualified */
    dtc_report(&s, 0xC12300, false); /* a pass resets the counter */
    dtc_report(&s, 0xC12300, true);
    dtc_report(&s, 0xC12300, true);
    CHECK(!(e->status & DTC_TF));
    CHECK(dtc_report(&s, 0xC12300, true) == 1);
    CHECK(e->status == (DTC_TF | DTC_TFTOC | DTC_PDTC | DTC_CDTC | DTC_TFSLC));
    CHECK(e->occurrences == 1);

    for (int i = 0; i < DTC_DEBOUNCE; i++) dtc_report(&s, 0xC12300, false);
    CHECK(!(e->status & DTC_TF));
    CHECK(e->status & DTC_CDTC);

    /* Failed this cycle: the next cycle keeps it pending. */
    dtc_operation_cycle(&s);
    CHECK(e->status & DTC_PDTC);
    CHECK(e->status & DTC_TNCTOC);
    /* Clean cycles age it out. */
    for (int c = 0; c < DTC_AGING_CYCLES; c++) {
        for (int i = 0; i < DTC_DEBOUNCE; i++) dtc_report(&s, 0xC12300, false);
        dtc_operation_cycle(&s);
    }
    CHECK(!(e->status & DTC_PDTC));
    CHECK(!(e->status & DTC_CDTC));
    CHECK(e->status & DTC_TFSLC); /* history survives until a clear */
    CHECK(dtc_clear(&s, DTC_ALL_GROUPS) == 1);
    CHECK(e->status == (DTC_TNCSLC | DTC_TNCTOC));
    CHECK(dtc_clear(&s, 0x123456) == -1);
    CHECK(dtc_report(&s, 0x999999, true) == -1);
}

static void test_dtc_filter(void) {
    dtc_store s;
    dtc_init(&s);
    dtc_register(&s, 0x000001, "a");
    dtc_register(&s, 0x000002, "b");
    for (int i = 0; i < DTC_DEBOUNCE; i++) dtc_report(&s, 0x000002, true);
    const dtc_entry *out[DTC_MAX];
    CHECK(dtc_filter(&s, DTC_CDTC, out, DTC_MAX) == 1);
    CHECK(out[0]->code == 0x000002);
    CHECK(dtc_filter(&s, 0xFF, out, DTC_MAX) == 2);
    CHECK(dtc_filter(&s, DTC_WIR, out, DTC_MAX) == 0);
}

/* ---------- UDS ---------- */

typedef struct {
    uint8_t workshop[8];
    size_t workshop_len;
    int resets;
    int restarts;
} fake_ecu;

static int fake_read(void *ctx, uint16_t did, uint8_t *out, size_t cap) {
    fake_ecu *f = ctx;
    if (did == 0xF190) {
        if (cap < 17) return -1;
        memcpy(out, "WQNXDEMO000000001", 17);
        return 17;
    }
    if (did == 0x0200) {
        memcpy(out, f->workshop, f->workshop_len);
        return (int)f->workshop_len;
    }
    return -1;
}

static int fake_write(void *ctx, uint16_t did, const uint8_t *data, size_t n, bool unlocked) {
    fake_ecu *f = ctx;
    if (did != 0x0200) return NRC_OUT_OF_RANGE;
    if (!unlocked) return NRC_SECURITY_DENIED;
    if (n > sizeof f->workshop) return NRC_BAD_LENGTH;
    memcpy(f->workshop, data, n);
    f->workshop_len = n;
    return 0;
}

static int fake_routine(void *ctx, uint8_t sub, uint16_t rid, const uint8_t *in, size_t n, bool unlocked,
                        uint8_t *out, size_t cap) {
    (void)in, (void)n, (void)cap;
    fake_ecu *f = ctx;
    if (rid != 0x0201 || sub != 0x01) return -NRC_OUT_OF_RANGE;
    if (!unlocked) return -NRC_SECURITY_DENIED;
    f->restarts++;
    out[0] = 0x00;
    return 1;
}

static void fake_reset(void *ctx, uint8_t type) {
    (void)type;
    ((fake_ecu *)ctx)->resets++;
}

static uint32_t fake_random(void *ctx) {
    (void)ctx;
    return 0x11223344u;
}

static uint8_t rsp[512];
static size_t rlen;
static uds_ecu U;
static dtc_store D;
static fake_ecu F;

static void uds_setup(void) {
    memset(&F, 0, sizeof F);
    dtc_init(&D);
    dtc_register(&D, 0xC12300, "wheel speed sensor lost");
    dtc_register(&D, 0x500100, "brake light deadline miss");
    uds_hooks h = {fake_read, fake_write, fake_routine, fake_reset, fake_random, &F};
    uds_init(&U, &D, &h);
}

static void req(const uint8_t *r, size_t n, uint64_t now) { rlen = uds_handle(&U, r, n, rsp, sizeof rsp, now); }

static int is_nrc(uint8_t sid, uint8_t nrc) { return rlen == 3 && rsp[0] == 0x7F && rsp[1] == sid && rsp[2] == nrc; }

static void unlock(uint64_t now) {
    req(BYTES(0x10, 0x03), now);
    req(BYTES(0x27, 0x01), now);
    uint32_t seed = ((uint32_t)rsp[2] << 24) | ((uint32_t)rsp[3] << 16) | ((uint32_t)rsp[4] << 8) | rsp[5];
    uint32_t key = uds_key_from_seed(seed);
    uint8_t k[6] = {0x27, 0x02, (uint8_t)(key >> 24), (uint8_t)(key >> 16), (uint8_t)(key >> 8), (uint8_t)key};
    req(k, 6, now);
}

static void test_uds_basics(void) {
    uds_setup();
    req(BYTES(0x10, 0x03), 0);
    CHECK(rlen == 6 && rsp[0] == 0x50 && rsp[1] == 0x03 && rsp[2] == 0x00 && rsp[3] == 50);
    CHECK(U.session == UDS_SESSION_EXTENDED);
    req(BYTES(0x10, 0x02), 0);
    CHECK(is_nrc(0x10, NRC_SUBFUNCTION_NOT_SUPPORTED));
    req(BYTES(0x10), 0);
    CHECK(is_nrc(0x10, NRC_BAD_LENGTH));
    req(BYTES(0x3E, 0x00), 0);
    CHECK(rlen == 2 && rsp[0] == 0x7E);
    req(BYTES(0x3E, 0x80), 0);
    CHECK(rlen == 0); /* suppressed */
    req(BYTES(0x85, 0x01), 0);
    CHECK(is_nrc(0x85, NRC_SERVICE_NOT_SUPPORTED));
}

static void test_uds_read_did(void) {
    uds_setup();
    req(BYTES(0x22, 0xF1, 0x90), 0);
    CHECK(rlen == 3 + 17 && rsp[0] == 0x62 && rsp[1] == 0xF1 && rsp[2] == 0x90);
    CHECK(memcmp(rsp + 3, "WQNXDEMO000000001", 17) == 0);
    req(BYTES(0x22, 0xF1, 0x90, 0x02, 0x00), 0); /* two DIDs in one request */
    CHECK(rlen == 3 + 17 + 2 && rsp[20] == 0x02 && rsp[21] == 0x00);
    req(BYTES(0x22, 0xAB, 0xCD), 0);
    CHECK(is_nrc(0x22, NRC_OUT_OF_RANGE));
    req(BYTES(0x22, 0xF1), 0);
    CHECK(is_nrc(0x22, NRC_BAD_LENGTH));
}

static void test_uds_security(void) {
    uds_setup();
    req(BYTES(0x27, 0x01), 0);
    CHECK(is_nrc(0x27, NRC_SERVICE_NOT_IN_SESSION));
    req(BYTES(0x10, 0x03), 0);
    req(BYTES(0x27, 0x02, 0, 0, 0, 0), 0);
    CHECK(is_nrc(0x27, NRC_SEQUENCE_ERROR));

    /* Wrong key three times: locked out. */
    for (int i = 0; i < 3; i++) {
        req(BYTES(0x27, 0x01), 0);
        CHECK(rlen == 6 && rsp[0] == 0x67);
        req(BYTES(0x27, 0x02, 0xDE, 0xAD, 0xBE, 0xEF), 0);
        CHECK(is_nrc(0x27, i < 2 ? NRC_INVALID_KEY : NRC_EXCEEDED_ATTEMPTS));
    }
    req(BYTES(0x27, 0x01), 1000);
    CHECK(is_nrc(0x27, NRC_DELAY_NOT_EXPIRED));

    unlock(UDS_LOCKOUT_MS + 1);
    CHECK(rlen == 2 && rsp[0] == 0x67 && rsp[1] == 0x02);
    CHECK(U.unlocked);
    req(BYTES(0x27, 0x01), UDS_LOCKOUT_MS + 2);
    CHECK(rlen == 6 && rsp[2] == 0 && rsp[3] == 0 && rsp[4] == 0 && rsp[5] == 0); /* already unlocked */

    /* S3 timeout drops session and security. */
    uds_tick(&U, UDS_LOCKOUT_MS + 2 + UDS_S3_MS + 1);
    CHECK(U.session == UDS_SESSION_DEFAULT && !U.unlocked);
}

static void test_uds_dtc_services(void) {
    uds_setup();
    for (int i = 0; i < DTC_DEBOUNCE; i++) dtc_report(&D, 0xC12300, true);

    req(BYTES(0x19, 0x01, 0x08), 0);
    CHECK(rlen == 6 && rsp[0] == 0x59 && rsp[1] == 0x01 && rsp[2] == DTC_AVAILABILITY_MASK && rsp[5] == 1);
    req(BYTES(0x19, 0x02, 0x08), 0);
    CHECK(rlen == 7 && rsp[3] == 0xC1 && rsp[4] == 0x23 && rsp[5] == 0x00 && (rsp[6] & DTC_CDTC));
    req(BYTES(0x19, 0x0A), 0);
    CHECK(rlen == 3 + 8);
    req(BYTES(0x19, 0x42), 0);
    CHECK(is_nrc(0x19, NRC_SUBFUNCTION_NOT_SUPPORTED));

    /* Clearing needs an unlocked tester (ECU policy). */
    req(BYTES(0x14, 0xFF, 0xFF, 0xFF), 0);
    CHECK(is_nrc(0x14, NRC_SECURITY_DENIED));
    unlock(0);
    req(BYTES(0x14, 0xFF, 0xFF, 0xFF), 0);
    CHECK(rlen == 1 && rsp[0] == 0x54);
    req(BYTES(0x19, 0x01, 0x08), 0);
    CHECK(rsp[5] == 0);
    req(BYTES(0x14, 0x12, 0x34, 0x56), 0);
    CHECK(is_nrc(0x14, NRC_OUT_OF_RANGE));
}

static void test_uds_write_routine_reset(void) {
    uds_setup();
    req(BYTES(0x2E, 0x02, 0x00, 'A'), 0);
    CHECK(is_nrc(0x2E, NRC_SERVICE_NOT_IN_SESSION));
    req(BYTES(0x10, 0x03), 0);
    req(BYTES(0x2E, 0x02, 0x00, 'A'), 0);
    CHECK(is_nrc(0x2E, NRC_SECURITY_DENIED));
    req(BYTES(0x31, 0x01, 0x02, 0x01), 0);
    CHECK(is_nrc(0x31, NRC_SECURITY_DENIED));
    unlock(0);
    req(BYTES(0x2E, 0x02, 0x00, 'W', 'S', '1'), 0);
    CHECK(rlen == 3 && rsp[0] == 0x6E);
    CHECK(F.workshop_len == 3 && F.workshop[0] == 'W');
    req(BYTES(0x31, 0x01, 0x02, 0x01), 0);
    CHECK(rlen == 5 && rsp[0] == 0x71 && rsp[2] == 0x02 && rsp[3] == 0x01 && F.restarts == 1);
    req(BYTES(0x31, 0x04, 0x02, 0x01), 0);
    CHECK(is_nrc(0x31, NRC_SUBFUNCTION_NOT_SUPPORTED));
    req(BYTES(0x11, 0x01), 0);
    CHECK(rlen == 2 && rsp[0] == 0x51 && F.resets == 1);
    CHECK(U.session == UDS_SESSION_DEFAULT && !U.unlocked);
}

/* ---------- DoIP ---------- */

static const doip_entity ENT = {0x1001, "WQNXDEMO000000001", {1, 2, 3, 4, 5, 6}, {0, 0, 0, 0, 0, 0}};

static size_t echo_diag(void *ctx, uint16_t sa, const uint8_t *req, size_t n, uint8_t *resp, size_t cap) {
    (void)ctx, (void)sa;
    if (n == 2 && req[0] == 0x3E && req[1] == 0x80) return 0;
    if (cap < n) return 0;
    for (size_t i = 0; i < n; i++) resp[i] = (uint8_t)(req[i] + 0x40 * (i == 0));
    return n;
}

static size_t msg(uint8_t *buf, uint16_t type, const uint8_t *payload, size_t n) {
    size_t k = doip_write_header(buf, 0x02, type, (uint32_t)n);
    memcpy(buf + k, payload, n);
    return k + n;
}

static void test_doip_header(void) {
    doip_header h;
    CHECK(doip_parse_header(BYTES(0x02, 0xFD, 0x00), &h) == -1);
    CHECK(doip_parse_header(BYTES(0x02, 0xFD, 0x80, 0x01, 0, 0, 0, 6), &h) == 0);
    CHECK(h.type == DOIP_DIAG_MSG && h.len == 6);
    CHECK(doip_parse_header(BYTES(0x02, 0xFE, 0x80, 0x01, 0, 0, 0, 6), &h) == DOIP_NACK_PATTERN + 1);
    CHECK(doip_parse_header(BYTES(0xFF, 0x00, 0x80, 0x01, 0, 0, 0, 6), &h) == DOIP_NACK_PATTERN + 1);
    CHECK(doip_parse_header(BYTES(0xFF, 0x00, 0x00, 0x01, 0, 0, 0, 0), &h) == 0);
    CHECK(doip_parse_header(BYTES(0x02, 0xFD, 0x12, 0x34, 0, 0, 0, 0), &h) == DOIP_NACK_UNKNOWN_TYPE + 1);
    CHECK(doip_parse_header(BYTES(0x02, 0xFD, 0x80, 0x01, 0, 1, 0, 0), &h) == DOIP_NACK_TOO_LARGE + 1);
}

static void test_doip_session(void) {
    doip_conn c;
    doip_conn_init(&c, &ENT);
    uint8_t in[64], out[256];
    bool close;
    size_t n, k;

    /* Diagnostic before routing activation: NACK and close. */
    n = msg(in, DOIP_DIAG_MSG, BYTES(0x0E, 0x00, 0x10, 0x01, 0x3E, 0x00));
    k = doip_handle(&c, in, n, out, sizeof out, &close, echo_diag, NULL);
    CHECK(close && k == 13 && out[3] == 0x03 && out[12] == DOIP_DNACK_INVALID_SA);

    /* Bad tester address. */
    doip_conn_init(&c, &ENT);
    n = msg(in, DOIP_ROUTING_REQ, BYTES(0x12, 0x34, 0x00, 0, 0, 0, 0));
    k = doip_handle(&c, in, n, out, sizeof out, &close, echo_diag, NULL);
    CHECK(close && out[12] == DOIP_RA_UNKNOWN_SOURCE);

    /* Good activation. */
    doip_conn_init(&c, &ENT);
    n = msg(in, DOIP_ROUTING_REQ, BYTES(0x0E, 0x00, 0x00, 0, 0, 0, 0));
    k = doip_handle(&c, in, n, out, sizeof out, &close, echo_diag, NULL);
    CHECK(!close && k == 17 && out[3] == 0x06 && out[8] == 0x0E && out[10] == 0x10 && out[11] == 0x01 &&
          out[12] == DOIP_RA_SUCCESS);

    /* Diagnostic: positive ACK then the response. */
    n = msg(in, DOIP_DIAG_MSG, BYTES(0x0E, 0x00, 0x10, 0x01, 0x3E, 0x00));
    k = doip_handle(&c, in, n, out, sizeof out, &close, echo_diag, NULL);
    CHECK(!close && k == 13 + 14);
    CHECK(out[2] == 0x80 && out[3] == 0x02 && out[12] == 0x00);
    CHECK(out[15] == 0x80 && out[16] == 0x01 && out[20] == 0x06);
    CHECK(out[21] == 0x10 && out[22] == 0x01 && out[23] == 0x0E && out[24] == 0x00 && out[25] == 0x7E);

    /* Suppressed response: ACK only. */
    n = msg(in, DOIP_DIAG_MSG, BYTES(0x0E, 0x00, 0x10, 0x01, 0x3E, 0x80));
    k = doip_handle(&c, in, n, out, sizeof out, &close, echo_diag, NULL);
    CHECK(k == 13);

    /* Wrong target address. */
    n = msg(in, DOIP_DIAG_MSG, BYTES(0x0E, 0x00, 0x20, 0x02, 0x3E, 0x00));
    k = doip_handle(&c, in, n, out, sizeof out, &close, echo_diag, NULL);
    CHECK(!close && out[12] == DOIP_DNACK_UNKNOWN_TA);

    /* A second tester on the same socket is refused. */
    n = msg(in, DOIP_ROUTING_REQ, BYTES(0x0E, 0x01, 0x00, 0, 0, 0, 0));
    k = doip_handle(&c, in, n, out, sizeof out, &close, echo_diag, NULL);
    CHECK(close && out[12] == DOIP_RA_SA_MISMATCH);

    /* Length in header doesn't match bytes given. */
    n = msg(in, DOIP_ALIVE_REQ, NULL, 0);
    k = doip_handle(&c, in, n + 1, out, sizeof out, &close, echo_diag, NULL);
    CHECK(out[3] == 0x00 && out[8] == DOIP_NACK_BAD_LENGTH);

    /* Broken header pattern closes the connection. */
    k = doip_handle(&c, BYTES(0x02, 0x02, 0x00, 0x07, 0, 0, 0, 0), out, sizeof out, &close, echo_diag, NULL);
    CHECK(close && k == 9 && out[8] == DOIP_NACK_PATTERN);
}

static void test_doip_udp(void) {
    uint8_t out[128];
    size_t k = doip_handle_udp(&ENT, BYTES(0xFF, 0x00, 0x00, 0x01, 0, 0, 0, 0), out, sizeof out);
    CHECK(k == 8 + 32 && out[3] == 0x04 && memcmp(out + 8, ENT.vin, 17) == 0 && out[25] == 0x10 && out[26] == 0x01);
    uint8_t byvin[8 + 17];
    doip_write_header(byvin, 0x02, DOIP_VEHICLE_ID_REQ_VIN, 17);
    memcpy(byvin + 8, "WQNXDEMO000000001", 17);
    CHECK(doip_handle_udp(&ENT, byvin, sizeof byvin, out, sizeof out) == 40);
    memcpy(byvin + 8, "XXXXXXXXXXXXXXXXX", 17);
    CHECK(doip_handle_udp(&ENT, byvin, sizeof byvin, out, sizeof out) == 0);
}

int main(void) {
    test_dtc_debounce_and_aging();
    test_dtc_filter();
    test_uds_basics();
    test_uds_read_did();
    test_uds_security();
    test_uds_dtc_services();
    test_uds_write_routine_reset();
    test_doip_header();
    test_doip_session();
    test_doip_udp();
    printf("%d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}

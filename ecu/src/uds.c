#include "uds.h"

#include <string.h>

#define SUPPRESS_BIT 0x80u

static size_t negative(uint8_t *resp, size_t cap, uint8_t sid, uint8_t nrc) {
    if (cap < 3) return 0;
    resp[0] = UDS_NEGATIVE;
    resp[1] = sid;
    resp[2] = nrc;
    return 3;
}

static void put_u16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static void put_u32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static uint32_t get_u32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

uint32_t uds_key_from_seed(uint32_t seed) {
    uint32_t x = seed ^ 0xC0FFEE42u;
    x = (x << 7) | (x >> 25);
    return x + 0x12345678u;
}

static void enter_default(uds_ecu *u) {
    u->session = UDS_SESSION_DEFAULT;
    u->unlocked = false;
    u->seed_pending = false;
}

void uds_init(uds_ecu *u, dtc_store *dtcs, const uds_hooks *hooks) {
    memset(u, 0, sizeof *u);
    u->dtcs = dtcs;
    if (hooks) u->hooks = *hooks;
    enter_default(u);
}

void uds_tick(uds_ecu *u, uint64_t now_ms) {
    if (u->session != UDS_SESSION_DEFAULT && now_ms - u->last_request_ms > UDS_S3_MS) enter_default(u);
}

static size_t svc_session(uds_ecu *u, const uint8_t *req, size_t n, uint8_t *resp, size_t cap) {
    if (n != 2) return negative(resp, cap, req[0], NRC_BAD_LENGTH);
    uint8_t sub = req[1] & 0x7F;
    if (sub != UDS_SESSION_DEFAULT && sub != UDS_SESSION_EXTENDED)
        return negative(resp, cap, req[0], NRC_SUBFUNCTION_NOT_SUPPORTED);
    /* Any session transition relocks security access (ISO 14229-1 9.2). */
    enter_default(u);
    u->session = sub;
    if (req[1] & SUPPRESS_BIT) return 0;
    if (cap < 6) return 0;
    resp[0] = 0x50;
    resp[1] = sub;
    put_u16(resp + 2, UDS_P2_MS);
    put_u16(resp + 4, UDS_P2_STAR_MS / 10);
    return 6;
}

static size_t svc_reset(uds_ecu *u, const uint8_t *req, size_t n, uint8_t *resp, size_t cap) {
    if (n != 2) return negative(resp, cap, req[0], NRC_BAD_LENGTH);
    uint8_t sub = req[1] & 0x7F;
    if (sub != 0x01 && sub != 0x03) return negative(resp, cap, req[0], NRC_SUBFUNCTION_NOT_SUPPORTED);
    enter_default(u);
    if (u->hooks.reset) u->hooks.reset(u->hooks.ctx, sub);
    if (req[1] & SUPPRESS_BIT) return 0;
    resp[0] = 0x51;
    resp[1] = sub;
    return 2;
}

static size_t svc_tester_present(const uint8_t *req, size_t n, uint8_t *resp, size_t cap) {
    if (n != 2) return negative(resp, cap, req[0], NRC_BAD_LENGTH);
    if ((req[1] & 0x7F) != 0x00) return negative(resp, cap, req[0], NRC_SUBFUNCTION_NOT_SUPPORTED);
    if (req[1] & SUPPRESS_BIT) return 0;
    resp[0] = 0x7E;
    resp[1] = 0x00;
    return 2;
}

static size_t svc_read_did(uds_ecu *u, const uint8_t *req, size_t n, uint8_t *resp, size_t cap) {
    if (n < 3 || (n - 1) % 2 != 0) return negative(resp, cap, req[0], NRC_BAD_LENGTH);
    size_t k = 0;
    resp[k++] = 0x62;
    for (size_t i = 1; i < n; i += 2) {
        uint16_t did = (uint16_t)((req[i] << 8) | req[i + 1]);
        if (k + 2 > cap) return negative(resp, cap, req[0], NRC_BAD_LENGTH);
        int len = u->hooks.read_did ? u->hooks.read_did(u->hooks.ctx, did, resp + k + 2, cap - k - 2) : -1;
        if (len < 0) return negative(resp, cap, req[0], NRC_OUT_OF_RANGE);
        put_u16(resp + k, did);
        k += 2 + (size_t)len;
    }
    return k;
}

static size_t svc_write_did(uds_ecu *u, const uint8_t *req, size_t n, uint8_t *resp, size_t cap) {
    if (u->session != UDS_SESSION_EXTENDED) return negative(resp, cap, req[0], NRC_SERVICE_NOT_IN_SESSION);
    if (n < 4) return negative(resp, cap, req[0], NRC_BAD_LENGTH);
    uint16_t did = (uint16_t)((req[1] << 8) | req[2]);
    int rc = u->hooks.write_did ? u->hooks.write_did(u->hooks.ctx, did, req + 3, n - 3, u->unlocked)
                                : NRC_OUT_OF_RANGE;
    if (rc) return negative(resp, cap, req[0], (uint8_t)rc);
    resp[0] = 0x6E;
    put_u16(resp + 1, did);
    return 3;
}

static size_t svc_security(uds_ecu *u, const uint8_t *req, size_t n, uint8_t *resp, size_t cap,
                           uint64_t now) {
    if (n < 2) return negative(resp, cap, req[0], NRC_BAD_LENGTH);
    if (u->session != UDS_SESSION_EXTENDED) return negative(resp, cap, req[0], NRC_SERVICE_NOT_IN_SESSION);
    uint8_t sub = req[1] & 0x7F;
    if (sub == 0x01) { /* requestSeed, level 1 */
        if (n != 2) return negative(resp, cap, req[0], NRC_BAD_LENGTH);
        if (now < u->lockout_until_ms) return negative(resp, cap, req[0], NRC_DELAY_NOT_EXPIRED);
        resp[0] = 0x67;
        resp[1] = sub;
        if (u->unlocked) {
            put_u32(resp + 2, 0); /* already unlocked: zero seed */
        } else {
            uint32_t s = u->hooks.random32 ? u->hooks.random32(u->hooks.ctx) : 0x5EED5EEDu;
            if (s == 0) s = 1;
            u->seed = s;
            u->seed_pending = true;
            put_u32(resp + 2, s);
        }
        return 6;
    }
    if (sub == 0x02) { /* sendKey */
        if (n != 6) return negative(resp, cap, req[0], NRC_BAD_LENGTH);
        if (!u->seed_pending) return negative(resp, cap, req[0], NRC_SEQUENCE_ERROR);
        u->seed_pending = false;
        if (get_u32(req + 2) != uds_key_from_seed(u->seed)) {
            if (++u->failed_attempts >= UDS_MAX_KEY_ATTEMPTS) {
                u->failed_attempts = 0;
                u->lockout_until_ms = now + UDS_LOCKOUT_MS;
                return negative(resp, cap, req[0], NRC_EXCEEDED_ATTEMPTS);
            }
            return negative(resp, cap, req[0], NRC_INVALID_KEY);
        }
        u->failed_attempts = 0;
        u->unlocked = true;
        resp[0] = 0x67;
        resp[1] = sub;
        return 2;
    }
    return negative(resp, cap, req[0], NRC_SUBFUNCTION_NOT_SUPPORTED);
}

static size_t svc_clear_dtc(uds_ecu *u, const uint8_t *req, size_t n, uint8_t *resp, size_t cap) {
    if (n != 4) return negative(resp, cap, req[0], NRC_BAD_LENGTH);
    /* ECU policy: clearing fault memory needs an unlocked tester. */
    if (!u->unlocked) return negative(resp, cap, req[0], NRC_SECURITY_DENIED);
    uint32_t group = ((uint32_t)req[1] << 16) | ((uint32_t)req[2] << 8) | req[3];
    if (dtc_clear(u->dtcs, group) < 0) return negative(resp, cap, req[0], NRC_OUT_OF_RANGE);
    resp[0] = 0x54;
    return 1;
}

static size_t put_dtc_list(uint8_t *resp, size_t k, size_t cap, const dtc_entry **list, size_t count) {
    for (size_t i = 0; i < count && k + 4 <= cap; i++) {
        resp[k++] = (uint8_t)(list[i]->code >> 16);
        resp[k++] = (uint8_t)(list[i]->code >> 8);
        resp[k++] = (uint8_t)list[i]->code;
        resp[k++] = list[i]->status & DTC_AVAILABILITY_MASK;
    }
    return k;
}

static size_t svc_read_dtc(uds_ecu *u, const uint8_t *req, size_t n, uint8_t *resp, size_t cap) {
    if (n < 2) return negative(resp, cap, req[0], NRC_BAD_LENGTH);
    uint8_t sub = req[1] & 0x7F;
    const dtc_entry *list[DTC_MAX];
    if (sub == 0x01 || sub == 0x02) { /* numberOfDTCByStatusMask / DTCByStatusMask */
        if (n != 3) return negative(resp, cap, req[0], NRC_BAD_LENGTH);
        size_t count = dtc_filter(u->dtcs, req[2], list, DTC_MAX);
        resp[0] = 0x59;
        resp[1] = sub;
        resp[2] = DTC_AVAILABILITY_MASK;
        if (sub == 0x01) {
            resp[3] = 0x01; /* DTCFormatIdentifier: ISO 14229-1 */
            put_u16(resp + 4, (uint16_t)count);
            return 6;
        }
        return put_dtc_list(resp, 3, cap, list, count);
    }
    if (sub == 0x0A) { /* reportSupportedDTC */
        if (n != 2) return negative(resp, cap, req[0], NRC_BAD_LENGTH);
        size_t count = u->dtcs->n;
        for (size_t i = 0; i < count; i++) list[i] = &u->dtcs->e[i];
        resp[0] = 0x59;
        resp[1] = sub;
        resp[2] = DTC_AVAILABILITY_MASK;
        return put_dtc_list(resp, 3, cap, list, count);
    }
    return negative(resp, cap, req[0], NRC_SUBFUNCTION_NOT_SUPPORTED);
}

static size_t svc_routine(uds_ecu *u, const uint8_t *req, size_t n, uint8_t *resp, size_t cap) {
    if (n < 4) return negative(resp, cap, req[0], NRC_BAD_LENGTH);
    uint8_t sub = req[1] & 0x7F;
    if (sub < 0x01 || sub > 0x03) return negative(resp, cap, req[0], NRC_SUBFUNCTION_NOT_SUPPORTED);
    if (u->session != UDS_SESSION_EXTENDED) return negative(resp, cap, req[0], NRC_SERVICE_NOT_IN_SESSION);
    uint16_t rid = (uint16_t)((req[2] << 8) | req[3]);
    if (!u->hooks.routine || cap < 4) return negative(resp, cap, req[0], NRC_OUT_OF_RANGE);
    int rc = u->hooks.routine(u->hooks.ctx, sub, rid, req + 4, n - 4, u->unlocked, resp + 4, cap - 4);
    if (rc < 0) return negative(resp, cap, req[0], (uint8_t)(-rc));
    if (req[1] & SUPPRESS_BIT) return 0;
    resp[0] = 0x71;
    resp[1] = sub;
    put_u16(resp + 2, rid);
    return 4 + (size_t)rc;
}

size_t uds_handle(uds_ecu *u, const uint8_t *req, size_t n, uint8_t *resp, size_t cap, uint64_t now) {
    if (n == 0 || cap < 8) return 0;
    uds_tick(u, now);
    u->last_request_ms = now;
    switch (req[0]) {
    case UDS_SID_SESSION: return svc_session(u, req, n, resp, cap);
    case UDS_SID_RESET: return svc_reset(u, req, n, resp, cap);
    case UDS_SID_TESTER_PRESENT: return svc_tester_present(req, n, resp, cap);
    case UDS_SID_READ_DID: return svc_read_did(u, req, n, resp, cap);
    case UDS_SID_WRITE_DID: return svc_write_did(u, req, n, resp, cap);
    case UDS_SID_SECURITY: return svc_security(u, req, n, resp, cap, now);
    case UDS_SID_CLEAR_DTC: return svc_clear_dtc(u, req, n, resp, cap);
    case UDS_SID_READ_DTC: return svc_read_dtc(u, req, n, resp, cap);
    case UDS_SID_ROUTINE: return svc_routine(u, req, n, resp, cap);
    default: return negative(resp, cap, req[0], NRC_SERVICE_NOT_SUPPORTED);
    }
}

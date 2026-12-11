#include "doip.h"

#include <string.h>

static uint16_t get_u16(const uint8_t *p) { return (uint16_t)((p[0] << 8) | p[1]); }

static void put_u16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static bool known_type(uint16_t t) {
    switch (t) {
    case DOIP_VEHICLE_ID_REQ:
    case DOIP_VEHICLE_ID_REQ_EID:
    case DOIP_VEHICLE_ID_REQ_VIN:
    case DOIP_ROUTING_REQ:
    case DOIP_ALIVE_REQ:
    case DOIP_ALIVE_RESP:
    case DOIP_DIAG_MSG: return true;
    default: return false;
    }
}

int doip_parse_header(const uint8_t *buf, size_t n, doip_header *h) {
    if (n < DOIP_HDR_LEN) return -1;
    h->version = buf[0];
    h->type = get_u16(buf + 2);
    h->len = ((uint32_t)buf[4] << 24) | ((uint32_t)buf[5] << 16) | ((uint32_t)buf[6] << 8) | buf[7];
    if ((uint8_t)(buf[0] ^ buf[1]) != 0xFFu) return DOIP_NACK_PATTERN + 1;
    bool id_req = h->type >= DOIP_VEHICLE_ID_REQ && h->type <= DOIP_VEHICLE_ID_REQ_VIN;
    bool version_ok = h->version == DOIP_VERSION_2012 || h->version == DOIP_VERSION_2019 ||
                      (h->version == DOIP_VERSION_DEFAULT && id_req);
    if (!version_ok) return DOIP_NACK_PATTERN + 1;
    if (!known_type(h->type)) return DOIP_NACK_UNKNOWN_TYPE + 1;
    if (h->len > DOIP_MAX_PAYLOAD) return DOIP_NACK_TOO_LARGE + 1;
    return 0;
}

size_t doip_write_header(uint8_t *out, uint8_t version, uint16_t type, uint32_t len) {
    out[0] = version;
    out[1] = (uint8_t)~version;
    put_u16(out + 2, type);
    out[4] = (uint8_t)(len >> 24);
    out[5] = (uint8_t)(len >> 16);
    out[6] = (uint8_t)(len >> 8);
    out[7] = (uint8_t)len;
    return DOIP_HDR_LEN;
}

static uint8_t reply_version(uint8_t v) {
    return (v == DOIP_VERSION_2012 || v == DOIP_VERSION_2019) ? v : DOIP_VERSION_2012;
}

size_t doip_generic_nack(uint8_t *out, uint8_t version, uint8_t code) {
    size_t k = doip_write_header(out, reply_version(version), DOIP_GENERIC_NACK, 1);
    out[k++] = code;
    return k;
}

size_t doip_announcement(uint8_t *out, size_t cap, const doip_entity *e, uint8_t version) {
    const uint32_t len = 17 + 2 + 6 + 6 + 1;
    if (cap < DOIP_HDR_LEN + len) return 0;
    size_t k = doip_write_header(out, reply_version(version), DOIP_VEHICLE_ANNOUNCE, len);
    memcpy(out + k, e->vin, 17);
    k += 17;
    put_u16(out + k, e->logical_addr);
    k += 2;
    memcpy(out + k, e->eid, 6);
    k += 6;
    memcpy(out + k, e->gid, 6);
    k += 6;
    out[k++] = 0x00; /* further action: none */
    return k;
}

void doip_conn_init(doip_conn *c, const doip_entity *e) {
    memset(c, 0, sizeof *c);
    c->entity = e;
    c->version = DOIP_VERSION_2012;
}

static bool tester_address(uint16_t sa) { return sa >= 0x0E00 && sa <= 0x0FFF; }

static size_t routing_response(doip_conn *c, uint16_t tester, uint8_t code, uint8_t *out) {
    size_t k = doip_write_header(out, c->version, DOIP_ROUTING_RESP, 9);
    put_u16(out + k, tester);
    put_u16(out + k + 2, c->entity->logical_addr);
    out[k + 4] = code;
    memset(out + k + 5, 0, 4);
    return k + 9;
}

static size_t diag_nack(doip_conn *c, uint16_t tester, uint8_t code, uint8_t *out) {
    size_t k = doip_write_header(out, c->version, DOIP_DIAG_NACK, 5);
    put_u16(out + k, c->entity->logical_addr);
    put_u16(out + k + 2, tester);
    out[k + 4] = code;
    return k + 5;
}

size_t doip_handle(doip_conn *c, const uint8_t *msg, size_t n, uint8_t *out, size_t cap, bool *close_after,
                   doip_diag_fn diag, void *ctx) {
    *close_after = false;
    if (cap < 64) return 0;
    doip_header h;
    int rc = doip_parse_header(msg, n, &h);
    if (rc < 0) return 0;
    if (rc > 0) {
        /* A broken pattern means we can't trust framing any more: close. */
        *close_after = rc == DOIP_NACK_PATTERN + 1;
        return doip_generic_nack(out, h.version, (uint8_t)(rc - 1));
    }
    if (n != DOIP_HDR_LEN + h.len) return doip_generic_nack(out, h.version, DOIP_NACK_BAD_LENGTH);
    c->version = reply_version(h.version);
    const uint8_t *p = msg + DOIP_HDR_LEN;

    switch (h.type) {
    case DOIP_VEHICLE_ID_REQ:
        if (h.len != 0) return doip_generic_nack(out, h.version, DOIP_NACK_BAD_LENGTH);
        return doip_announcement(out, cap, c->entity, h.version);

    case DOIP_ROUTING_REQ: {
        if (h.len != 7 && h.len != 11) {
            *close_after = true;
            return doip_generic_nack(out, h.version, DOIP_NACK_BAD_LENGTH);
        }
        uint16_t sa = get_u16(p);
        uint8_t type = p[2];
        if (!tester_address(sa)) {
            *close_after = true;
            return routing_response(c, sa, DOIP_RA_UNKNOWN_SOURCE, out);
        }
        if (type != 0x00 && type != 0x01) {
            *close_after = true;
            return routing_response(c, sa, DOIP_RA_UNSUPPORTED_TYPE, out);
        }
        if (c->active && c->tester_addr != sa) {
            *close_after = true;
            return routing_response(c, sa, DOIP_RA_SA_MISMATCH, out);
        }
        c->active = true;
        c->tester_addr = sa;
        return routing_response(c, sa, DOIP_RA_SUCCESS, out);
    }

    case DOIP_ALIVE_REQ: {
        if (h.len != 0) return doip_generic_nack(out, h.version, DOIP_NACK_BAD_LENGTH);
        size_t k = doip_write_header(out, c->version, DOIP_ALIVE_RESP, 2);
        put_u16(out + k, c->tester_addr);
        return k + 2;
    }

    case DOIP_ALIVE_RESP: return 0;

    case DOIP_DIAG_MSG: {
        if (h.len < 5) return doip_generic_nack(out, h.version, DOIP_NACK_BAD_LENGTH);
        uint16_t sa = get_u16(p), ta = get_u16(p + 2);
        if (!c->active || sa != c->tester_addr) {
            *close_after = true;
            return diag_nack(c, sa, DOIP_DNACK_INVALID_SA, out);
        }
        if (ta != c->entity->logical_addr) return diag_nack(c, sa, DOIP_DNACK_UNKNOWN_TA, out);
        size_t k = doip_write_header(out, c->version, DOIP_DIAG_ACK, 5);
        put_u16(out + k, c->entity->logical_addr);
        put_u16(out + k + 2, sa);
        out[k + 4] = 0x00;
        k += 5;
        size_t room = cap - k - DOIP_HDR_LEN - 4;
        size_t rlen = diag ? diag(ctx, sa, p + 4, h.len - 4, out + k + DOIP_HDR_LEN + 4, room) : 0;
        if (rlen == 0) return k;
        k += doip_write_header(out + k, c->version, DOIP_DIAG_MSG, (uint32_t)(4 + rlen));
        put_u16(out + k, c->entity->logical_addr);
        put_u16(out + k + 2, sa);
        return k + 4 + rlen;
    }

    default: /* identification by EID/VIN over TCP: answer only when it matches */
        return 0;
    }
}

size_t doip_handle_udp(const doip_entity *e, const uint8_t *msg, size_t n, uint8_t *out, size_t cap) {
    doip_header h;
    int rc = doip_parse_header(msg, n, &h);
    if (rc < 0) return 0;
    if (rc > 0) return doip_generic_nack(out, h.version, (uint8_t)(rc - 1));
    if (n != DOIP_HDR_LEN + h.len) return doip_generic_nack(out, h.version, DOIP_NACK_BAD_LENGTH);
    const uint8_t *p = msg + DOIP_HDR_LEN;
    switch (h.type) {
    case DOIP_VEHICLE_ID_REQ:
        return h.len == 0 ? doip_announcement(out, cap, e, h.version) : 0;
    case DOIP_VEHICLE_ID_REQ_EID:
        return h.len == 6 && memcmp(p, e->eid, 6) == 0 ? doip_announcement(out, cap, e, h.version) : 0;
    case DOIP_VEHICLE_ID_REQ_VIN:
        return h.len == 17 && memcmp(p, e->vin, 17) == 0 ? doip_announcement(out, cap, e, h.version) : 0;
    default: return 0;
    }
}

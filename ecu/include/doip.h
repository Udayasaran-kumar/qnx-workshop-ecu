/* DoIP (ISO 13400-2) framing and per-connection state machine. No sockets in here. */
#ifndef ECU_DOIP_H
#define ECU_DOIP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define DOIP_PORT 13400
#define DOIP_HDR_LEN 8
#define DOIP_MAX_PAYLOAD 4096u
#define DOIP_VERSION_2012 0x02
#define DOIP_VERSION_2019 0x03
#define DOIP_VERSION_DEFAULT 0xFF /* only allowed on vehicle identification requests */

/* Payload types */
#define DOIP_GENERIC_NACK 0x0000
#define DOIP_VEHICLE_ID_REQ 0x0001
#define DOIP_VEHICLE_ID_REQ_EID 0x0002
#define DOIP_VEHICLE_ID_REQ_VIN 0x0003
#define DOIP_VEHICLE_ANNOUNCE 0x0004
#define DOIP_ROUTING_REQ 0x0005
#define DOIP_ROUTING_RESP 0x0006
#define DOIP_ALIVE_REQ 0x0007
#define DOIP_ALIVE_RESP 0x0008
#define DOIP_DIAG_MSG 0x8001
#define DOIP_DIAG_ACK 0x8002
#define DOIP_DIAG_NACK 0x8003

/* Generic header NACK codes */
#define DOIP_NACK_PATTERN 0x00
#define DOIP_NACK_UNKNOWN_TYPE 0x01
#define DOIP_NACK_TOO_LARGE 0x02
#define DOIP_NACK_OUT_OF_MEMORY 0x03
#define DOIP_NACK_BAD_LENGTH 0x04

/* Routing activation response codes */
#define DOIP_RA_UNKNOWN_SOURCE 0x00
#define DOIP_RA_SOCKET_TAKEN 0x02
#define DOIP_RA_SA_MISMATCH 0x03
#define DOIP_RA_UNSUPPORTED_TYPE 0x06
#define DOIP_RA_SUCCESS 0x10

/* Diagnostic message NACK codes */
#define DOIP_DNACK_INVALID_SA 0x02
#define DOIP_DNACK_UNKNOWN_TA 0x03
#define DOIP_DNACK_TOO_LARGE 0x04

typedef struct {
    uint8_t version;
    uint16_t type;
    uint32_t len;
} doip_header;

typedef struct {
    uint16_t logical_addr; /* this ECU's address, e.g. 0x1001 */
    char vin[18];          /* 17 chars + NUL */
    uint8_t eid[6];
    uint8_t gid[6];
} doip_entity;

typedef struct {
    const doip_entity *entity;
    uint8_t version;      /* version the tester spoke, echoed back */
    bool active;          /* routing activated */
    uint16_t tester_addr; /* source address registered at routing activation */
} doip_conn;

/* Diagnostic callback: UDS request in, response out. Returns response length (0 = none). */
typedef size_t (*doip_diag_fn)(void *ctx, uint16_t source, const uint8_t *req, size_t n, uint8_t *resp,
                               size_t cap);

/* Parse a header. Returns 0 when valid, -1 if fewer than 8 bytes, or a generic NACK code + 1
 * (so 1..5) when the header must be rejected. */
int doip_parse_header(const uint8_t *buf, size_t n, doip_header *h);
size_t doip_write_header(uint8_t *out, uint8_t version, uint16_t type, uint32_t len);
size_t doip_generic_nack(uint8_t *out, uint8_t version, uint8_t code);
size_t doip_announcement(uint8_t *out, size_t cap, const doip_entity *e, uint8_t version);

void doip_conn_init(doip_conn *c, const doip_entity *e);

/* Handle one complete message (header + payload). Writes zero or more DoIP messages to out.
 * Sets *close_after when the spec requires the TCP connection to be closed after sending. */
size_t doip_handle(doip_conn *c, const uint8_t *msg, size_t n, uint8_t *out, size_t cap, bool *close_after,
                   doip_diag_fn diag, void *ctx);

/* Handle one UDP datagram (vehicle identification). Returns bytes written to out (0 = ignore). */
size_t doip_handle_udp(const doip_entity *e, const uint8_t *msg, size_t n, uint8_t *out, size_t cap);

#endif

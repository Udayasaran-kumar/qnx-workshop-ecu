/* UDS (ISO 14229-1) service dispatcher. Transport-independent: give it a request, get a response. */
#ifndef ECU_UDS_H
#define ECU_UDS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "dtc.h"

/* Service IDs */
#define UDS_SID_SESSION 0x10
#define UDS_SID_RESET 0x11
#define UDS_SID_CLEAR_DTC 0x14
#define UDS_SID_READ_DTC 0x19
#define UDS_SID_READ_DID 0x22
#define UDS_SID_SECURITY 0x27
#define UDS_SID_WRITE_DID 0x2E
#define UDS_SID_ROUTINE 0x31
#define UDS_SID_TESTER_PRESENT 0x3E
#define UDS_NEGATIVE 0x7F

/* Negative response codes */
#define NRC_SERVICE_NOT_SUPPORTED 0x11
#define NRC_SUBFUNCTION_NOT_SUPPORTED 0x12
#define NRC_BAD_LENGTH 0x13
#define NRC_CONDITIONS_NOT_CORRECT 0x22
#define NRC_SEQUENCE_ERROR 0x24
#define NRC_OUT_OF_RANGE 0x31
#define NRC_SECURITY_DENIED 0x33
#define NRC_INVALID_KEY 0x35
#define NRC_EXCEEDED_ATTEMPTS 0x36
#define NRC_DELAY_NOT_EXPIRED 0x37
#define NRC_SUBFUNCTION_NOT_IN_SESSION 0x7E
#define NRC_SERVICE_NOT_IN_SESSION 0x7F

#define UDS_SESSION_DEFAULT 0x01
#define UDS_SESSION_EXTENDED 0x03

#define UDS_S3_MS 5000u            /* session falls back to default after this much silence */
#define UDS_P2_MS 50u
#define UDS_P2_STAR_MS 5000u
#define UDS_MAX_KEY_ATTEMPTS 3
#define UDS_LOCKOUT_MS 10000u

/* ECU-specific callbacks. Return values:
 *   read_did:  bytes written, or -1 if the DID is unknown
 *   write_did: 0 on success, or an NRC (e.g. NRC_OUT_OF_RANGE)
 *   routine:   bytes of status record written (>= 0), or -NRC
 */
typedef struct {
    int (*read_did)(void *ctx, uint16_t did, uint8_t *out, size_t cap);
    int (*write_did)(void *ctx, uint16_t did, const uint8_t *data, size_t n, bool unlocked);
    int (*routine)(void *ctx, uint8_t sub, uint16_t rid, const uint8_t *in, size_t n, bool unlocked,
                   uint8_t *out, size_t cap);
    void (*reset)(void *ctx, uint8_t type);
    uint32_t (*random32)(void *ctx);
    void *ctx;
} uds_hooks;

typedef struct {
    uint8_t session;
    bool unlocked;
    bool seed_pending;
    uint32_t seed;
    uint8_t failed_attempts;
    uint64_t lockout_until_ms;
    uint64_t last_request_ms;
    dtc_store *dtcs;
    uds_hooks hooks;
} uds_ecu;

void uds_init(uds_ecu *u, dtc_store *dtcs, const uds_hooks *hooks);
/* Call periodically: drops back to the default session (and relocks) after S3 of silence. */
void uds_tick(uds_ecu *u, uint64_t now_ms);
/* Handle one request. Returns the response length, 0 when the positive response is suppressed. */
size_t uds_handle(uds_ecu *u, const uint8_t *req, size_t n, uint8_t *resp, size_t cap, uint64_t now_ms);
/* Demo seed/key algorithm (not secure; a real ECU uses an HSM-backed algorithm). */
uint32_t uds_key_from_seed(uint32_t seed);

#endif

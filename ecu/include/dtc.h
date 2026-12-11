/* Diagnostic trouble code store (ISO 14229-1 status byte, counter-based debounce). */
#ifndef ECU_DTC_H
#define ECU_DTC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define DTC_MAX 16
#define DTC_DEBOUNCE 3   /* consecutive reports needed to qualify a fail or a pass */
#define DTC_AGING_CYCLES 3 /* clean operation cycles before a confirmed DTC is forgotten */
#define DTC_ALL_GROUPS 0xFFFFFFu

/* Status bits, ISO 14229-1 D.2 */
#define DTC_TF 0x01u     /* testFailed */
#define DTC_TFTOC 0x02u  /* testFailedThisOperationCycle */
#define DTC_PDTC 0x04u   /* pendingDTC */
#define DTC_CDTC 0x08u   /* confirmedDTC */
#define DTC_TNCSLC 0x10u /* testNotCompletedSinceLastClear */
#define DTC_TFSLC 0x20u  /* testFailedSinceLastClear */
#define DTC_TNCTOC 0x40u /* testNotCompletedThisOperationCycle */
#define DTC_WIR 0x80u    /* warningIndicatorRequested (not supported) */
#define DTC_AVAILABILITY_MASK 0x7Fu

typedef struct {
    uint32_t code; /* 3-byte DTC number */
    uint8_t status;
    int8_t fdc; /* fault detection counter, -DTC_DEBOUNCE..DTC_DEBOUNCE */
    uint8_t aging;
    uint32_t occurrences;
    char name[32];
} dtc_entry;

typedef struct {
    dtc_entry e[DTC_MAX];
    size_t n;
} dtc_store;

void dtc_init(dtc_store *s);
/* Returns 0, or -1 if the store is full or the code is already registered. */
int dtc_register(dtc_store *s, uint32_t code, const char *name);
dtc_entry *dtc_find(dtc_store *s, uint32_t code);
/* Feed one test result. Returns 1 if the status byte changed, 0 if not, -1 for an unknown code. */
int dtc_report(dtc_store *s, uint32_t code, bool failed);
/* Start a new operation cycle (ignition on): ages and clears pending codes. */
void dtc_operation_cycle(dtc_store *s);
/* Clear one DTC or all (DTC_ALL_GROUPS). Returns number cleared, -1 if the code is unknown. */
int dtc_clear(dtc_store *s, uint32_t group);
/* Copy entries whose status matches mask into out (up to cap). Returns the match count. */
size_t dtc_filter(const dtc_store *s, uint8_t mask, const dtc_entry **out, size_t cap);

#endif

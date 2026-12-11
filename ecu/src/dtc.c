#include "dtc.h"

#include <string.h>

#define STATUS_AFTER_CLEAR (DTC_TNCSLC | DTC_TNCTOC)

void dtc_init(dtc_store *s) { memset(s, 0, sizeof *s); }

dtc_entry *dtc_find(dtc_store *s, uint32_t code) {
    for (size_t i = 0; i < s->n; i++)
        if (s->e[i].code == code) return &s->e[i];
    return NULL;
}

int dtc_register(dtc_store *s, uint32_t code, const char *name) {
    if (s->n >= DTC_MAX || dtc_find(s, code) || code > 0xFFFFFFu) return -1;
    dtc_entry *e = &s->e[s->n++];
    memset(e, 0, sizeof *e);
    e->code = code;
    e->status = STATUS_AFTER_CLEAR;
    strncpy(e->name, name ? name : "", sizeof e->name - 1);
    return 0;
}

int dtc_report(dtc_store *s, uint32_t code, bool failed) {
    dtc_entry *e = dtc_find(s, code);
    if (!e) return -1;
    uint8_t before = e->status;
    if (failed) {
        e->fdc = (int8_t)((e->fdc < 0 ? 0 : e->fdc) + 1);
        if (e->fdc >= DTC_DEBOUNCE) {
            e->fdc = DTC_DEBOUNCE;
            if (!(e->status & DTC_TF)) e->occurrences++;
            e->status |= DTC_TF | DTC_TFTOC | DTC_PDTC | DTC_CDTC | DTC_TFSLC;
            e->status &= (uint8_t)~(DTC_TNCSLC | DTC_TNCTOC);
            e->aging = 0;
        }
    } else {
        e->fdc = (int8_t)((e->fdc > 0 ? 0 : e->fdc) - 1);
        if (e->fdc <= -DTC_DEBOUNCE) {
            e->fdc = -DTC_DEBOUNCE;
            e->status &= (uint8_t)~(DTC_TF | DTC_TNCSLC | DTC_TNCTOC);
        }
    }
    return e->status != before;
}

void dtc_operation_cycle(dtc_store *s) {
    for (size_t i = 0; i < s->n; i++) {
        dtc_entry *e = &s->e[i];
        bool tested = !(e->status & DTC_TNCTOC);
        bool failed_this_cycle = e->status & DTC_TFTOC;
        if (tested && !failed_this_cycle) {
            e->status &= (uint8_t)~DTC_PDTC;
            if ((e->status & DTC_CDTC) && ++e->aging >= DTC_AGING_CYCLES) {
                e->status &= (uint8_t)~DTC_CDTC;
                e->aging = 0;
            }
        }
        e->status &= (uint8_t)~DTC_TFTOC;
        e->status |= DTC_TNCTOC;
        e->fdc = 0;
    }
}

static void clear_one(dtc_entry *e) {
    e->status = STATUS_AFTER_CLEAR;
    e->fdc = 0;
    e->aging = 0;
}

int dtc_clear(dtc_store *s, uint32_t group) {
    if (group == DTC_ALL_GROUPS) {
        for (size_t i = 0; i < s->n; i++) clear_one(&s->e[i]);
        return (int)s->n;
    }
    dtc_entry *e = dtc_find(s, group);
    if (!e) return -1;
    clear_one(e);
    return 1;
}

size_t dtc_filter(const dtc_store *s, uint8_t mask, const dtc_entry **out, size_t cap) {
    size_t k = 0;
    for (size_t i = 0; i < s->n; i++) {
        if ((s->e[i].status & DTC_AVAILABILITY_MASK & mask) == 0) continue;
        if (out && k < cap) out[k] = &s->e[i];
        k++;
    }
    return k;
}

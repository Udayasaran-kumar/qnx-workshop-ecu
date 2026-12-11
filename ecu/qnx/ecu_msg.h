/* Messages between wheelsim and ecud over QNX native message passing (name_open / MsgSend). */
#ifndef ECU_MSG_H
#define ECU_MSG_H

#include <stdint.h>
#include <sys/iomsg.h>

#define ECU_VEHICLE_NAME "ecu-vehicle" /* name_attach() name, visible in /dev/name/local */
#define ECU_MSG_SAMPLE (_IO_MAX + 1)

typedef struct {
    uint16_t type; /* ECU_MSG_SAMPLE */
    uint16_t subtype;
    uint32_t seq;
    uint16_t wheel_kmh_x100; /* wheel speed, 0.01 km/h */
    uint8_t brake_on;
    uint8_t pad;
    uint32_t deadline_misses; /* 10 Hz periods that woke more than 20 ms late */
    int32_t pid;
} ecu_sample_msg;

#endif

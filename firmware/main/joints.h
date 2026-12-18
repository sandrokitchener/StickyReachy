#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

// Called only under the serial mutex. All nine unicast reads must succeed
// before formatting, including fresh per-ID alert bits from these replies.
static bool joint_report(char *out, size_t capacity)
{
    int32_t positions[9];
    bool alerts[9];
    for (unsigned i = 0; i < 9; ++i) {
        if (query(10 + i, DXL_POSITION, &positions[i])) return false;
        alerts[i] = attempts[i].alert;
    }
    size_t used = 0;
    for (unsigned i = 0; i < 9; ++i) {
        int n = snprintf(out + used, capacity - used,
                         "%s{\"id\":%u,\"position_ticks\":%d,\"alert\":%s}%s",
                         i ? "," : "{\"joints\":[", 10 + i, (int)positions[i],
                         alerts[i] ? "true" : "false", i == 8 ? "]}" : "");
        if (n < 0 || (size_t)n >= capacity - used) return false;
        used += n;
    }
    return true;
}

#if STICK_LAN_MOTION
// A fresh idle snapshot, separate from the engine's verified-stop receipt.
static bool torque_report(char *out, size_t capacity)
{
    int32_t torque[9];
    bool alerts[9], off = true;
    for (unsigned i = 0; i < 9; i++) {
        if (query(10 + i, DXL_TORQUE, &torque[i]) || (torque[i] != 0 && torque[i] != 1))
            return false;
        alerts[i] = attempts[i].alert;
        if (torque[i]) off = false;
    }
    size_t used = 0;
    for (unsigned i = 0; i < 9; i++) {
        int n = snprintf(out + used, capacity - used,
                         "%s{\"id\":%u,\"torque\":%d,\"alert\":%s}",
                         i ? "," : "{\"motors\":[", 10 + i, (int)torque[i],
                         alerts[i] ? "true" : "false");
        if (n < 0 || (size_t)n >= capacity - used) return false;
        used += n;
    }
    int n = snprintf(out + used, capacity - used, "],\"all_off\":%s}", off ? "true" : "false");
    return n > 0 && (size_t)n < capacity - used;
}
#endif

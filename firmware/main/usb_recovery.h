#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    uint32_t since;
    unsigned attempts;
    bool waiting;
} usb_recovery_t;

static inline bool usb_retry_due(usb_recovery_t *r, uint32_t now, int mv, bool idle)
{
    static const unsigned delays[] = {3000, 8000, 20000};
    if (mv >= 0 && mv < 1000) r->attempts = 0;
    if (!idle || mv < 4000 || r->attempts >= sizeof(delays)/sizeof(delays[0])) {
        r->waiting = false;
        return false;
    }
    if (!r->waiting) {
        r->waiting = true;
        r->since = now;
        return false;
    }
    if (now - r->since < delays[r->attempts]) return false;
    r->since = now;
    r->attempts++;
    return true;
}

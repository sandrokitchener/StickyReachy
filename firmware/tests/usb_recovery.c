#include <assert.h>
#include "../main/usb_recovery.h"

int main(void)
{
    usb_recovery_t r = {0};
    assert(!usb_retry_due(&r, 0, 5000, true));
    assert(!usb_retry_due(&r, 3000, 5000, false));
    assert(!usb_retry_due(&r, 8000, 5000, true));
    assert(!usb_retry_due(&r, 11000, -1, true));
    assert(!usb_retry_due(&r, 15000, 3600, true));
    assert(!usb_retry_due(&r, 16000, 4800, true));
    assert(!usb_retry_due(&r, 18999, 4800, true));
    assert(usb_retry_due(&r, 19000, 4800, true));
    assert(usb_retry_due(&r, 27000, 4800, true));
    assert(usb_retry_due(&r, 47000, 4800, true));
    assert(!usb_retry_due(&r, 90000, 4800, true));
    assert(!usb_retry_due(&r, 110000, 4800, true));
    assert(!usb_retry_due(&r, 120000, 0, true));
    assert(!usb_retry_due(&r, UINT32_MAX-999, 4800, true));
    assert(usb_retry_due(&r, 2000, 4800, true));

    // Failed attach events between quiet samples must not restart the clock.
    r = (usb_recovery_t){0};
    for (unsigned t = 0; t < 3000; t += 600)
        assert(!usb_retry_due(&r, t, 4800, true));
    assert(usb_retry_due(&r, 3000, 4800, true));
    assert(!usb_retry_due(&r, 11000, 4800, false));
    assert(!usb_retry_due(&r, 12000, 4800, true));
    assert(!usb_retry_due(&r, 19999, 4800, true));
    assert(usb_retry_due(&r, 20000, 4800, true));
}

#pragma once
#include <stdatomic.h>
#include <stdint.h>

enum { CAMERA_VID = 0x38fb, CAMERA_PID = 0x1002 };

// Only the camera task negotiates. The HTTP task can sample the receipt even
// while a control request is in progress. Lengths exclude the USB setup packet.
typedef struct {
    _Atomic(const char *) stage;
    atomic_uint version, requested, interval;
    atomic_int received, status;
    _Atomic(const char *) length_source;
} camera_probe_info_t;

extern camera_probe_info_t camera_probe;

static inline void reset_camera_probe(void)
{
    camera_probe.stage = "idle";
    camera_probe.version = camera_probe.requested = camera_probe.interval = 0;
    camera_probe.received = camera_probe.status = -1;
    camera_probe.length_source = "none";
}

#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <string.h>

enum { LEFT_START_MIN = 56, LEFT_START_MAX = 100, LEFT_SWEEP_TICKS = 341 };

// Protocol 2.0 packets. No caller-supplied register or payload.
static uint16_t dxl_crc(const uint8_t *data, size_t n)
{
    uint16_t crc = 0;
    while (n--) {
        crc ^= *data++ << 8;
        for (int bit = 0; bit < 8; bit++)
            crc = (crc << 1) ^ ((crc & 0x8000) ? 0x8005 : 0);
    }
    return crc;
}

typedef enum {
    DXL_PING, DXL_POSITION, DXL_FAULT, DXL_TELEMETRY,
    DXL_MODE, DXL_OFFSET, DXL_MIN, DXL_MAX, DXL_SHUTDOWN, DXL_REPLY_MODE,
    DXL_TORQUE, DXL_WATCHDOG, DXL_PWM, DXL_ACCEL, DXL_SPEED, DXL_GOAL,
    DXL_MOVING, DXL_STARTUP, DXL_ACK
} dxl_operation_t;

// Each entry fixes the request address and the expected unstuffed reply width.
static const struct { uint8_t address, width; const char *name; } dxl_ops[] = {
    [DXL_PING]      = {0,   3, "ping"},
    [DXL_POSITION]  = {132, 4, "read"},
    [DXL_FAULT]     = {70,  1, "fault"},
    [DXL_TELEMETRY] = {144, 3, "telemetry"},
    [DXL_MODE]      = {10,  2, "drive_mode"},
    [DXL_OFFSET]    = {20,  4, "offset"},
    [DXL_MIN]       = {52,  4, "min"},
    [DXL_MAX]       = {48,  4, "max"},
    [DXL_SHUTDOWN]  = {63,  1, "shutdown"},
    [DXL_REPLY_MODE]= {68,  2, "reply_mode"},
    [DXL_TORQUE]    = {64,  1, "torque"},
    [DXL_WATCHDOG]  = {98,  1, "watchdog"},
    [DXL_PWM]       = {100, 2, "pwm"},
    [DXL_ACCEL]     = {108, 4, "accel"},
    [DXL_SPEED]     = {112, 4, "speed"},
    [DXL_GOAL]      = {116, 4, "goal"},
    [DXL_MOVING]    = {122, 1, "moving"},
    [DXL_STARTUP]   = {60,  1, "startup"},
    [DXL_ACK]       = {0,   0, "ack"},
};

static size_t dxl_request(uint8_t *out, uint8_t id, dxl_operation_t op)
{
    if (id < 10 || id > 18 || (unsigned)op >= DXL_ACK) return 0;
    if (op > DXL_TELEMETRY && id != 17 && id != 18) {
#if STICK_LAN_MOTION
        if (op != DXL_TORQUE) return 0; // Fixed one-byte READ 64, never a write.
#else
        return 0;
#endif
    }
    const bool ping = op == DXL_PING;
    uint8_t bytes[] = {0xff, 0xff, 0xfd, 0, id, ping ? 3 : 7, 0,
                       ping ? 1 : 2, dxl_ops[op].address, 0, dxl_ops[op].width, 0};
    size_t n = ping ? 8 : 12;
    memcpy(out, bytes, n);
    uint16_t crc = dxl_crc(bytes, n);
    out[n] = crc;
    out[n+1] = crc >> 8;
    return n + 2;
}

// The only WRITE serializer. Only the two antenna IDs and fixed RAM registers.
// Allowed values cannot form the FF FF FD sequence that needs stuffing.
static size_t dxl_write_antenna(uint8_t out[16], uint8_t id, dxl_operation_t op, int32_t value)
{
    if ((id != 17 && id != 18) || value < 0) return 0;
    switch (op) {
    case DXL_TORQUE: if (value > 1) return 0; break;
    case DXL_WATCHDOG: if (value != 0 && value != 15) return 0; break;
    case DXL_PWM: if (value < 1 || value > 885) return 0; break;
    case DXL_SPEED: case DXL_ACCEL: if (value > 32767) return 0; break;
    case DXL_GOAL:
        if (value > 4095) return 0;
        if (id == 18 && !(value >= LEFT_START_MIN && value <= LEFT_START_MAX) &&
            !(value >= LEFT_START_MIN + LEFT_SWEEP_TICKS &&
              value <= LEFT_START_MAX + LEFT_SWEEP_TICKS)) return 0;
        break;
    default: return 0;
    }
    const size_t width = dxl_ops[op].width;
    const uint8_t header[] = {255,255,253,0,id,5+width,0,3,dxl_ops[op].address,0};
    memcpy(out, header, sizeof(header));
    memcpy(out + sizeof(header), &value, width);
    size_t n = sizeof(header) + width;
    uint16_t crc = dxl_crc(out, n);
    out[n] = crc;
    out[n+1] = crc >> 8;
    return n + 2;
}

// NULL means valid data. Only a fully validated reply updates the outputs.
static const char *dxl_rejection(const uint8_t *p, size_t n, uint8_t id,
                                 dxl_operation_t op, int32_t *value, bool *alert)
{
    if ((unsigned)op >= sizeof(dxl_ops)/sizeof(*dxl_ops)) return "operation";
    if (n < 11 || n > 16) return "size";
    if (memcmp(p, "\xff\xff\xfd\x00", 4)) return "header";
    if (p[5] != n-7 || p[6]) return "length";
    if (dxl_crc(p, n-2) != (p[n-2] | (p[n-1] << 8))) return "crc";
    if (p[4] != id) return "id";
    if (p[7] != 0x55) return "opcode";
    // Protocol 2.0 D7 is an independent hardware alert. D0-D6 report instruction errors.
    if (p[8] & 0x7f) return "instruction_error";
    uint8_t data[4] = {0};
    size_t count = 0;
    for (size_t i = 9; i < n-2; ++i) {
        if (count == sizeof(data)) return "parameters";
        data[count++] = p[i];
        if (count >= 3 && !memcmp(data+count-3, "\xff\xff\xfd", 3)) {
            if (++i >= n-2 || p[i] != 0xfd) return "stuffing";
        }
    }
    if (count != dxl_ops[op].width) return "parameters";
    if (value) memcpy(value, data, 4);  // ESP32-S3 is little endian
    *alert = (p[8] & 0x80) != 0;
    return NULL;
}

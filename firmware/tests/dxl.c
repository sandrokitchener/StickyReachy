#include <assert.h>
#include "../main/dxl.h"

static void set_error(uint8_t *p, size_t n, uint8_t error)
{
    p[8] = error;
    uint16_t crc = dxl_crc(p, n-2);
    p[n-2] = crc;
    p[n-1] = crc >> 8;
}

// Independent vectors from ROBOTIS dynamixel-sdk Protocol2PacketHandler.updateCRC.
int main(void)
{
    uint8_t ping[] = {255,255,253,0,10,3,0,1,26,82};
    uint8_t read[] = {255,255,253,0,17,7,0,2,132,0,4,0,120,149};
    uint8_t reply[] = {255,255,253,0,17,8,0,85,0,0,8,0,0,31,222};
    uint8_t model[] = {255,255,253,0,10,7,0,85,0,66,4,1,221,232};
    uint8_t stuffed[] = {255,255,253,0,17,9,0,85,0,255,255,253,253,255,141,31};
    uint8_t frame[16];
    int32_t ticks;
    bool alert = false;
    assert(dxl_request(frame, 10, DXL_PING) == sizeof(ping));
    assert(!memcmp(frame, ping, sizeof(ping)));
    assert(dxl_request(frame, 17, DXL_POSITION) == sizeof(read));
    assert(!memcmp(frame, read, sizeof(read)));
    assert(!dxl_request(frame, 254, DXL_POSITION));
    assert(!dxl_rejection(model, sizeof(model), 10, DXL_PING, NULL, &alert) && !alert);
    assert(!strcmp(dxl_rejection(model, sizeof(model), 10, DXL_POSITION, &ticks, &alert), "parameters"));
    assert(!dxl_rejection(stuffed, sizeof(stuffed), 17, DXL_POSITION, &ticks, &alert) && ticks == -131073);
    assert(!dxl_rejection(reply, sizeof(reply), 17, DXL_POSITION, &ticks, &alert) && ticks == 2048);
    assert(!strcmp(dxl_rejection(reply, sizeof(reply), 18, DXL_POSITION, &ticks, &alert), "id"));
    assert(!strcmp(dxl_rejection(reply, sizeof(reply)-1, 17, DXL_POSITION, &ticks, &alert), "length"));
    reply[10] ^= 1;
    assert(!strcmp(dxl_rejection(reply, sizeof(reply), 17, DXL_POSITION, &ticks, &alert), "crc"));
    reply[10] ^= 1;
    set_error(model, sizeof(model), 0x80);
    assert(!dxl_rejection(model, sizeof(model), 10, DXL_PING, NULL, &alert) && alert);
    alert = false;
    set_error(reply, sizeof(reply), 0x80);
    assert(!dxl_rejection(reply, sizeof(reply), 17, DXL_POSITION, &ticks, &alert) && alert && ticks == 2048);
    ticks = -10;
    for (int e = 1; e <= 255; e++) {
        if (e == 0x80) continue;
        set_error(reply, sizeof(reply), e);
        assert(!strcmp(dxl_rejection(reply, sizeof(reply), 17, DXL_POSITION, &ticks, &alert), "instruction_error"));
        assert(alert && ticks == -10);
    }
    set_error(reply, sizeof(reply), 0);
    assert(!dxl_rejection(reply, sizeof(reply), 17, DXL_POSITION, &ticks, &alert) && !alert && ticks == 2048);
    uint8_t fault_req[] = {255,255,253,0,17,7,0,2,70,0,1,0,89,35};
    uint8_t telemetry_req[] = {255,255,253,0,17,7,0,2,144,0,3,0,126,151};
    uint8_t fault[] = {255,255,253,0,17,5,0,85,128,1,77,161};
    uint8_t clean[] = {255,255,253,0,17,5,0,85,0,0,65,161};
    uint8_t telemetry[] = {255,255,253,0,17,7,0,85,0,50,0,31,6,198};
    uint8_t err[] = {255,255,253,0,17,4,0,85,130,46,136};
    assert(dxl_request(frame, 17, DXL_FAULT) == sizeof(fault_req));
    assert(!memcmp(frame, fault_req, sizeof(fault_req)));
    assert(dxl_request(frame, 17, DXL_TELEMETRY) == sizeof(telemetry_req));
    assert(!memcmp(frame, telemetry_req, sizeof(telemetry_req)));
    assert(!dxl_request(frame, 9, DXL_FAULT));
    assert(!dxl_request(frame, 19, DXL_TELEMETRY));
    assert(!dxl_request(frame, 17, (dxl_operation_t)99));
    int32_t value = -1;
    assert(!dxl_rejection(fault, sizeof(fault), 17, DXL_FAULT, &value, &alert));
    assert(value == 1 && alert);
    assert(!strcmp(dxl_rejection(err, sizeof(err), 17, DXL_FAULT, &value, &alert), "instruction_error"));
    assert(!strcmp(dxl_rejection(telemetry, sizeof(telemetry), 17, DXL_FAULT, &value, &alert), "parameters"));
    assert(!strcmp(dxl_rejection(clean, sizeof(clean)-1, 17, DXL_FAULT, &value, &alert), "length"));
    clean[9] ^= 1;
    assert(!strcmp(dxl_rejection(clean, sizeof(clean), 17, DXL_FAULT, &value, &alert), "crc"));
    assert(value == 1 && alert);
    clean[9] ^= 1;
    assert(!dxl_rejection(clean, sizeof(clean), 17, DXL_FAULT, &value, &alert));
    assert(value == 0 && !alert);
    assert(!dxl_rejection(telemetry, sizeof(telemetry), 17, DXL_TELEMETRY, &value, &alert));
    assert(value == ((31 << 16) | 50) && !alert);
#if STICK_LAN_MOTION
    assert(dxl_request(frame, 16, DXL_TORQUE) == 14 && frame[4] == 16 &&
           frame[7] == 2 && frame[8] == 64 && frame[10] == 1);
#else
    assert(!dxl_request(frame, 16, DXL_TORQUE));
#endif
    assert(dxl_request(frame, 18, DXL_TORQUE) == 14 && frame[4] == 18 && frame[8] == 64);
    for (int id = 0; id <= 255; ++id) {
        if (id == 17 || id == 18) continue;
        assert(!dxl_write_antenna(frame, id, DXL_TORQUE, 1));
        assert(!dxl_write_antenna(frame, id, DXL_GOAL, 79));
    }
    for (int goal = -1; goal <= 4096; ++goal) {
        bool allowed = (goal >= 56 && goal <= 100) || (goal >= 397 && goal <= 441);
        assert(dxl_write_antenna(frame, 18, DXL_GOAL, goal) == (allowed ? 16 : 0));
    }
    assert(dxl_write_antenna(frame, 18, DXL_GOAL, 420) == 16 && frame[4] == 18);
    assert(frame[7] == 3 && frame[8] == 116 && frame[10] == 164 && frame[11] == 1);
    assert(dxl_crc(frame, 14) == (frame[14] | frame[15] << 8));
    assert(!dxl_write_antenna(frame, 18, DXL_SHUTDOWN, 52));
    assert(!dxl_request(frame, 17, DXL_ACK));
    assert(!dxl_write_antenna(frame, 17, DXL_MODE, 3));
    assert(!dxl_write_antenna(frame, 17, DXL_SHUTDOWN, 52));
    assert(!dxl_write_antenna(frame, 17, DXL_TORQUE, 2));
    assert(!dxl_write_antenna(frame, 17, DXL_GOAL, -187));
    assert(!dxl_write_antenna(frame, 17, DXL_GOAL, 4096));
    assert(!dxl_write_antenna(frame, 17, DXL_PWM, 886));
    assert(!dxl_write_antenna(frame, 17, DXL_WATCHDOG, 1));
    size_t n = dxl_write_antenna(frame, 17, DXL_GOAL, 3909);
    assert(n == 16 && frame[4] == 17 && frame[5] == 9 && frame[7] == 3);
    assert(frame[8] == 116 && !frame[9] && frame[10] == 69 && frame[11] == 15);
    assert(dxl_crc(frame, 14) == (frame[14] | (frame[15] << 8)));
    // Real ID 17 Goal Position readback after the 3909 preload was acknowledged.
    const uint8_t goal_readback[] = {255,255,253,0,17,8,0,85,128,69,255,255,255,163,170};
    assert(!dxl_rejection(goal_readback, sizeof(goal_readback), 17, DXL_GOAL, &value, &alert));
    assert(alert && value == -187);
    set_error(err, sizeof(err), 128);
    assert(!dxl_rejection(err, sizeof(err), 17, DXL_ACK, NULL, &alert) && alert);
    set_error(err, sizeof(err), 129);
    assert(dxl_rejection(err, sizeof(err), 17, DXL_ACK, NULL, &alert));
}

#include <assert.h>
#define STICK_LAN_MOTION 1
#include "../main/dxl.h"

static struct {bool alert;} attempts[9];
static unsigned reads, fail_id;
static int last;

static const char *query(uint8_t id, dxl_operation_t op, int32_t *value)
{
    assert(id == 10 + reads && id <= 18 && op == DXL_TORQUE);
    uint8_t packet[16];
    assert(dxl_request(packet, id, op) == 14);
    assert(packet[4] == id && packet[7] == 2 && packet[8] == 64 && packet[10] == 1);
    assert(id >= 17 || !dxl_write_antenna(packet, id, op, 1));
    assert(id >= 17 || !dxl_request(packet, id, DXL_WATCHDOG));
    ++reads;
    if (id == fail_id) return "crc";
    attempts[id-10].alert = id == 10;
    *value = id == 18 ? last : 0;
    return NULL;
}

#include "../main/joints.h"

int main(void)
{
    char out[512];
    assert(torque_report(out, sizeof(out)) && reads == 9);
    assert(strstr(out, "{\"motors\":[{\"id\":10,\"torque\":0,\"alert\":true},") == out);
    assert(strstr(out, "{\"id\":18,\"torque\":0,\"alert\":false}],\"all_off\":true}"));
    reads = 0;
    last = 1;
    assert(torque_report(out, sizeof(out)) && reads == 9);
    assert(strstr(out, "{\"id\":18,\"torque\":1,\"alert\":false}],\"all_off\":false}"));
    reads = 0;
    assert(!torque_report(out, strlen(out)));
    reads = 0;
    last = 2;
    assert(!torque_report(out, sizeof(out)));
    last = 0;
    for (fail_id = 10; fail_id <= 18; ++fail_id) {
        reads = 0;
        out[0] = 0;
        assert(!torque_report(out, sizeof(out)) && reads == fail_id - 9 && !out[0]);
    }
    return 0;
}

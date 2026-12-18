#include <assert.h>
#include "../main/dxl.h"

static struct { bool alert; } attempts[9];
static unsigned reads, fail_id;
static const int32_t fixture[] = {INT32_MIN, INT32_MAX, 0, -1, 3, 4, 5, -187, 3908};

static const char *query(uint8_t id, dxl_operation_t op, int32_t *value)
{
    assert(id == 10 + reads && id <= 18 && op == DXL_POSITION);
    uint8_t packet[16];
    assert(dxl_request(packet, id, op) == 14);
    assert(packet[4] == id && packet[7] == 2 && packet[8] == 132 && packet[10] == 4);
    ++reads;
    if (id == fail_id) return "crc";
    attempts[id - 10].alert = id == 17;
    *value = fixture[id - 10];
    return NULL;
}

#include "../main/joints.h"

int main(void)
{
    (void)dxl_rejection;
    (void)dxl_write_antenna;
    const char expected[] = "{\"joints\":["
        "{\"id\":10,\"position_ticks\":-2147483648,\"alert\":false},"
        "{\"id\":11,\"position_ticks\":2147483647,\"alert\":false},"
        "{\"id\":12,\"position_ticks\":0,\"alert\":false},"
        "{\"id\":13,\"position_ticks\":-1,\"alert\":false},"
        "{\"id\":14,\"position_ticks\":3,\"alert\":false},"
        "{\"id\":15,\"position_ticks\":4,\"alert\":false},"
        "{\"id\":16,\"position_ticks\":5,\"alert\":false},"
        "{\"id\":17,\"position_ticks\":-187,\"alert\":true},"
        "{\"id\":18,\"position_ticks\":3908,\"alert\":false}]}";
    char out[sizeof(expected)] = {0};
    for (int i = 0; i < 9; ++i) attempts[i].alert = true;
    assert(joint_report(out, sizeof(out)) && reads == 9 && !strcmp(out, expected));
    reads = 0;
    assert(!joint_report(out, sizeof(out) - 1));
    for (fail_id = 10; fail_id <= 18; ++fail_id) {
        reads = 0;
        out[0] = 0;
        assert(!joint_report(out, sizeof(out)) && reads == fail_id - 9 && !out[0]);
    }
    return 0;
}

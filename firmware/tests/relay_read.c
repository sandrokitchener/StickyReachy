#include <assert.h>
#include "../main/relay_read.h"

typedef struct {
    uint8_t bytes[512];
    size_t pos, end, fragment;
} stream_t;

static bool exact(void *ctx, uint8_t *out, size_t n)
{
    stream_t *s = ctx;
    while (n) {
        size_t take = n > s->fragment ? s->fragment : n;
        if (s->pos + take > s->end) return false;
        memcpy(out, s->bytes + s->pos, take);
        s->pos += take;
        n -= take;
        out += take;
    }
    return true;
}

static void seal(uint8_t *p, size_t n)
{
    p[5] = n - 7;
    uint16_t crc = dxl_crc(p, n - 2);
    p[n-2] = crc;
    p[n-1] = crc >> 8;
}

int main(void)
{
    (void)dxl_rejection;
    uint8_t frame[64], tmp[64];
    relay_read_t req;
    size_t n = dxl_request(frame, 10, DXL_PING);
    assert(relay_read_request(frame, n, &req) && req.width == 3 && req.ids[0] == 10);
    n = dxl_request(frame, 18, DXL_POSITION);
    assert(relay_read_request(frame, n, &req) && req.width == 4 && req.ids[0] == 18);
    n = dxl_write_antenna(frame, 18, DXL_GOAL, 420);
    assert(!relay_read_request(frame, n, &req));
    uint8_t sync[] = {255,255,253,0,254,0,0,130,132,0,4,0,10,11,12,13,14,15,16,17,18,0,0};
    seal(sync, sizeof(sync));
    assert(relay_read_request(sync, sizeof(sync), &req) && req.count == 9 && req.width == 4);
    for (int inst = 0; inst < 256; ++inst) {
        memcpy(tmp, sync, sizeof(sync));
        tmp[7] = inst;
        seal(tmp, sizeof(sync));
        assert(relay_read_request(tmp, sizeof(sync), &req) == (inst == 0x82));
    }
    const struct { uint8_t index, bad; } invalid[] = {
        {0,0}, {3,1}, {4,10}, {6,1}, {8,144}, {9,1}, {10,0}, {10,17},
        {11,1}, {12,9}, {12,11}, {20,19}, {20,254},
    };
    for (size_t i = 0; i < sizeof(invalid)/sizeof(*invalid); ++i) {
        memcpy(tmp, sync, sizeof(sync));
        tmp[invalid[i].index] = invalid[i].bad;
        seal(tmp, sizeof(sync));
        assert(!relay_read_request(tmp, sizeof(sync), &req));
    }
    memcpy(tmp, sync, sizeof(sync));
    tmp[22] ^= 1;
    assert(!relay_read_request(tmp, sizeof(sync), &req));
    const char token[] = "0123456789abcdef0123456789abcdef";
    const char line[] = "STICKY-DXL/1 0123456789abcdef0123456789abcdef\n";
    const size_t auth_size = sizeof(line)-1;
    stream_t s = {.fragment = 1, .end = auth_size};
    memcpy(s.bytes, line, auth_size);
    assert(relay_auth(exact, &s, token));
    for (size_t i = 0; i < auth_size; ++i) {
        s.pos = 0;
        s.bytes[i] ^= 1;
        assert(!relay_auth(exact, &s, token));
        s.bytes[i] ^= 1;
    }
    memcpy(s.bytes + s.end, sync, sizeof(sync));
    s.end += sizeof(sync);
    s.end += dxl_request(s.bytes + s.end, 18, DXL_FAULT);
    for (size_t i = 1; i <= s.end; ++i) {
        s.pos = 0;
        s.fragment = i;
        assert(relay_auth(exact, &s, token) && s.pos == auth_size);
        assert(relay_receive(exact, &s, frame, RELAY_REQUEST_MAX) == sizeof(sync));
        assert(!memcmp(sync, frame, sizeof(sync)));
        assert(relay_receive(exact, &s, frame, RELAY_REQUEST_MAX) == 14 && s.pos == s.end);
        assert(!relay_receive(exact, &s, frame, RELAY_REQUEST_MAX));
    }
    for (size_t i = 0; i < sizeof(sync); ++i) {
        s.pos = auth_size;
        s.end = s.pos + i;
        assert(!relay_receive(exact, &s, frame, RELAY_REQUEST_MAX));
    }
    s.pos = auth_size;
    s.end = sizeof(s.bytes);
    s.bytes[auth_size+5] = 255;
    assert(!relay_receive(exact, &s, frame, RELAY_REQUEST_MAX) && s.pos == auth_size + 7);

    // Nine complete, stuffed status packets with D7 alert. Bigger than the
    // original 128-byte queue. The caller must preserve every byte and ID.
    uint8_t status[] = {255,255,253,0,10,0,0,85,128,255,255,253,253,255,0,0};
    s.pos = s.end = 0;
    for (unsigned i = 0; i < 9; ++i) {
        status[4] = 10 + i;
        seal(status, sizeof(status));
        memcpy(s.bytes + s.end, status, sizeof(status));
        s.end += sizeof(status);
    }
    assert(s.end == 144 && s.end <= RELAY_RX_QUEUE);
    for (unsigned i = 0; i < 9; ++i) {
        n = relay_receive(exact, &s, frame, RELAY_STATUS_MAX);
        assert(n == sizeof(status) && relay_status(frame, n, &req, i));
        assert(!relay_status(frame, n, &req, i + 1));
        frame[12] = 1;
        seal(frame, n);
        assert(!relay_status(frame, n, &req, i));
    }
    status[8] = 0x82;
    seal(status, 11);
    assert(relay_status(status, 11, &req, 8));
    status[10] ^= 1;
    assert(!relay_status(status, 11, &req, 8));
    return 0;
}

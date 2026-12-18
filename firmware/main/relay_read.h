#pragma once
#include "dxl.h"

// DXL Protocol 2.0. Only complete, validated read instructions reach USB.
// No instruction in this subset can contain a stuffed byte on the request.
enum {
    RELAY_IDS = 9, RELAY_READ_WIDTH = 16, RELAY_REQUEST_MAX = 14 + RELAY_IDS,
    RELAY_STATUS_MAX = 11 + RELAY_READ_WIDTH + RELAY_READ_WIDTH / 3,
    RELAY_TRAIN_MAX = RELAY_IDS * RELAY_STATUS_MAX, RELAY_RX_QUEUE = 512,
};
_Static_assert(RELAY_RX_QUEUE >= RELAY_TRAIN_MAX, "RX queue cannot hold a reply train");

typedef struct {
    uint8_t ids[RELAY_IDS], count, width;
} relay_read_t;

static bool relay_frame(const uint8_t *p, size_t n)
{
    return n >= 10 && !memcmp(p, "\xff\xff\xfd\x00", 4) && p[6] == 0 &&
           p[5] == n - 7 && dxl_crc(p, n - 2) == (p[n - 2] | (p[n - 1] << 8));
}

static bool relay_read_request(const uint8_t *p, size_t n, relay_read_t *out)
{
    if (n > RELAY_REQUEST_MAX || !relay_frame(p, n)) return false;
    relay_read_t req = {0};
    switch (p[7]) {
    case 0x01: // Unicast Ping
        if (n != 10) return false;
        req.width = 3;
        break;
    case 0x02: // Unicast Read
        if (n != 14) return false;
        break;
    case 0x82: // Sync Read
        if (p[4] != 0xfe || n < 15) return false;
        req.count = n - 14;
        memcpy(req.ids, p + 12, req.count);
        break;
    default:
        return false;
    }
    if (!req.count) {
        req.count = 1;
        req.ids[0] = p[4];
    }
    if (p[7] != 0x01) {
        if (p[9] || p[11] || !p[10] || p[10] > RELAY_READ_WIDTH || p[8] + p[10] > 147)
            return false;
        req.width = p[10];
    }
    unsigned seen = 0;
    for (unsigned i = 0; i < req.count; ++i) {
        if (req.ids[i] < 10 || req.ids[i] > 18) return false;
        unsigned bit = 1u << (req.ids[i] - 10);
        if (seen & bit) return false;
        seen |= bit;
    }
    *out = req;
    return true;
}

// Preserve the native wire bytes, alert and instruction-error status for
// the client. Reject corrupt, missing, duplicate and out-of-order responses.
static bool relay_status(const uint8_t *p, size_t n, const relay_read_t *req, unsigned index)
{
    if (index >= req->count || n < 11 || n > RELAY_STATUS_MAX || !relay_frame(p, n) ||
        p[4] != req->ids[index] || p[7] != 0x55) return false;
    if (p[8] & 0x7f) return n == 11;
    unsigned width = 0;
    for (size_t i = 9; i < n - 2; ++i) {
        ++width;
        if (i >= 11 && p[i-2] == 0xff && p[i-1] == 0xff && p[i] == 0xfd &&
            (++i >= n - 2 || p[i] != 0xfd)) return false;
    }
    return width == req->width;
}

// read_exact must consume exactly n bytes or return false. It cannot eat
// bytes from a second request coalesced by TCP.
typedef bool (*relay_reader_t)(void *ctx, uint8_t *dst, size_t n);
static size_t relay_receive(relay_reader_t read_exact, void *ctx, uint8_t *dst, size_t limit)
{
    if (limit < 10 || !read_exact(ctx, dst, 7)) return 0;
    if (memcmp(dst, "\xff\xff\xfd\x00", 4) || dst[6] || dst[5] < 3 ||
        7u + dst[5] > limit || !read_exact(ctx, dst + 7, dst[5])) return 0;
    return 7u + dst[5];
}

static bool relay_auth(relay_reader_t read_exact, void *ctx, const char *token)
{
    static const char prefix[] = "STICKY-DXL/1 ";
    uint8_t line[sizeof(prefix) + 128];
    size_t len = strlen(token);
    if (len < 32 || len > 128 || !read_exact(ctx, line, sizeof(prefix) + len)) return false;
    unsigned diff = line[sizeof(prefix)-1 + len] ^ '\n';
    for (size_t i = 0; i < sizeof(prefix)-1; ++i) diff |= line[i] ^ prefix[i];
    for (size_t i = 0; i < len; ++i) diff |= line[sizeof(prefix)-1 + i] ^ (uint8_t)token[i];
    return !diff;
}

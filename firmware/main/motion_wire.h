#pragma once
#include "relay_motion_policy.h"

#define MOTION_HELLO "STICKY-DXL/3\n"
#define HOLD_HELLO "STICKY-DXL/4\n"
#define RESUME_HELLO "STICKY-DXL/R\n"
#define LOCAL_HELLO "STICKY-DXL/L\n"
enum { WIRE_HEADER = 10, WIRE_TAG = 32, WIRE_PACKET = MOTION_POSE_BYTES,
       WIRE_MAX = WIRE_HEADER + WIRE_PACKET + WIRE_TAG };
typedef bool (*motion_mac_fn)(void *, const uint8_t *, size_t, uint8_t[WIRE_TAG]);
typedef struct {
    motion_mac_fn mac;
    void *ctx;
    uint64_t session;
    uint32_t sequence;
    uint8_t challenge[20];
    bool authenticated, local, hold;
    const uint8_t *resume_owner;
} motion_wire_t;

static void wire_close(motion_wire_t *w)
{
    *w = (motion_wire_t){0};
}

static void wire_begin(motion_wire_t *w, uint64_t session, const uint8_t nonce[16],
                       uint32_t now, motion_mac_fn mac, void *ctx)
{
    *w = (motion_wire_t){.session = session, .mac = mac, .ctx = ctx};
    memcpy(w->challenge, nonce, 16);
    for (unsigned i = 0; i < 4; ++i) w->challenge[16+i] = now >> (8*i);
}

static uint32_t wire_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static bool wire_match(motion_wire_t *w, const uint8_t *signed_data, size_t n, const uint8_t *tag)
{
    uint8_t expected[WIRE_TAG];
    if (!w->mac || !w->mac(w->ctx, signed_data, n, expected)) return false;
    volatile unsigned diff = 0;
    for (size_t i = 0; i < WIRE_TAG; ++i) diff |= expected[i] ^ tag[i];
    return diff == 0;
}

static bool wire_auth(motion_wire_t *w, const uint8_t response[32])
{
    uint8_t signed_data[sizeof(MOTION_HELLO)-1 + 20 + 16];
    const char *prefix=w->resume_owner ? RESUME_HELLO : w->hold ? HOLD_HELLO :
                       w->local ? LOCAL_HELLO : MOTION_HELLO;
    size_t len=sizeof(MOTION_HELLO)-1;
    memcpy(signed_data,prefix,len);
    memcpy(signed_data+len,w->challenge,20);
    len+=20;
    if (w->resume_owner) {
        memcpy(signed_data+len,w->resume_owner,16);
        len+=16;
    }
    if (!w->session || w->authenticated || !wire_match(w, signed_data, len, response)) {
        wire_close(w);
        return false;
    }
    w->authenticated = true;
    return true;
}

// Bind packet bytes to this nonce, sequence and firmware-clock timestamp.
// A single framing or integrity failure permanently invalidates the session.
static bool wire_verify(motion_wire_t *w, uint32_t now, const uint8_t *frame, size_t n,
                        motion_stamp_t *stamp)
{
    if (w->authenticated && frame && n >= WIRE_HEADER + 10 + WIRE_TAG && n <= WIRE_MAX &&
        frame[1] == 0 && (size_t)frame[0] + WIRE_HEADER + WIRE_TAG == n) {
        uint32_t seq = wire_u32(frame+2), issued = wire_u32(frame+6);
        uint8_t data[16 + WIRE_HEADER + WIRE_PACKET];
        memcpy(data, w->challenge, 16);
        memcpy(data+16, frame, n-WIRE_TAG);
        bool admissible = now-issued < MOTION_FRAME_MS;
#if STICK_LAN_MOTION
        // Only the locked engine knows whether a late frame can be discarded.
        admissible = admissible || motion_skippable(frame+WIRE_HEADER, frame[0], now-issued,
                                                     MOTION_IDLE_READ_RETRY_LIMIT_MS) ||
                     (w->hold && now-issued<INT32_MAX && frame[0]==23 && frame[WIRE_HEADER+7]==0x82) ||
                     (now-issued < (w->hold ? (uint32_t)INT32_MAX : MOTION_LEASE_MS) &&
                      motion_classify(frame+WIRE_HEADER, frame[0]).kind == WRITE_GOAL);
#endif
        if (seq && seq == w->sequence+1 && admissible &&
            wire_match(w, data, 16+n-WIRE_TAG, frame+n-WIRE_TAG)) {
            *stamp = (motion_stamp_t){w->session, seq, issued};
            w->sequence = seq;
            return true;
        }
    }
    wire_close(w);
    return false;
}

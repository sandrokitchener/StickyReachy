#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <stdio.h>

#define LAN_DISCOVERY "STICKY-REACHY/2"
typedef bool (*lan_sign_fn)(void *, const uint8_t *, size_t, uint8_t[32]);

// The fixed domain and strict nonce format keep discovery separate from
// both the DXL/2 challenge and authenticated serial frames.
static size_t lan_discover(const char *query, size_t len, const char *ip, const char *mac,
                           lan_sign_fn sign, char *json, size_t capacity)
{
    const char prefix[] = LAN_DISCOVERY "? ";
    if (len != sizeof(prefix)-1 + 32 || memcmp(query, prefix, sizeof(prefix)-1)) return 0;
    const char *nonce = query + sizeof(prefix)-1;
    for (unsigned i = 0; i < 32; i++) {
        char c = nonce[i];
        if (!(c >= '0' && c <= '9') && !(c >= 'a' && c <= 'f')) return 0;
    }
    char msg[96];
    int n = snprintf(msg, sizeof(msg), LAN_DISCOVERY "\n%.32s\n%s\n%s", nonce, ip, mac);
    uint8_t tag[32];
    if (n < 0 || (size_t)n >= sizeof(msg) || !sign(NULL, (const uint8_t *)msg, n, tag)) return 0;
    const char hex[] = "0123456789abcdef";
    char proof[65] = {0};
    for (unsigned i = 0; i < sizeof(tag); i++) {
        proof[2*i] = hex[tag[i] >> 4];
        proof[2*i+1] = hex[tag[i] & 15];
    }
    n = snprintf(json, capacity, "{\"protocol\":\"sticky-reachy-v1\",\"ip\":\"%s\","
        "\"mac\":\"%s\",\"nonce\":\"%.32s\",\"proof\":\"%s\"}", ip, mac, nonce, proof);
    return n > 0 && (size_t)n < capacity ? (size_t)n : 0;
}

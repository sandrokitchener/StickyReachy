#include <assert.h>
#include "../main/lan_discovery.h"

#define NONCE "00112233445566778899aabbccddeeff"
#define IP "192.168.123.250"
#define MAC "00:11:22:33:44:55"

static bool fake_sign(void *ctx, const uint8_t *msg, size_t n, uint8_t tag[32])
{
    const char expected[] = "STICKY-REACHY/2\n" NONCE "\n" IP "\n" MAC;
    assert(!ctx && n == sizeof(expected)-1 && !memcmp(msg, expected, n));
    for (unsigned i = 0; i < 32; ++i) tag[i] = 255-i;
    return true;
}

static bool refuse(void *ctx, const uint8_t *msg, size_t n, uint8_t tag[32])
{
    (void)ctx; (void)msg; (void)n; (void)tag;
    return false;
}

int main(void)
{
    char query[] = "STICKY-REACHY/2? " NONCE;
    const size_t n = sizeof(query)-1;
    char reply[224];
    size_t len = lan_discover(query, n, IP, MAC, fake_sign, reply, sizeof(reply));
    const char expected[] = "{\"protocol\":\"sticky-reachy-v1\",\"ip\":\"" IP "\","
        "\"mac\":\"" MAC "\",\"nonce\":\"" NONCE "\","
        "\"proof\":\"fffefdfcfbfaf9f8f7f6f5f4f3f2f1f0efeeedecebeae9e8e7e6e5e4e3e2e1e0\"}";
    assert(len == sizeof(expected)-1 && !strcmp(reply, expected));
    assert(!lan_discover(query, n, IP, MAC, refuse, reply, sizeof(reply)));
    assert(!lan_discover(query, n, IP, MAC, fake_sign, reply, len));
    assert(!lan_discover(query, n-1, IP, MAC, fake_sign, reply, sizeof(reply)));
    assert(!lan_discover(query, n+1, IP, MAC, fake_sign, reply, sizeof(reply)));
    query[n-1] = 'X';
    assert(!lan_discover(query, n, IP, MAC, fake_sign, reply, sizeof(reply)));
    query[n-1] = 'f';
    query[0] = 's';
    assert(!lan_discover(query, n, IP, MAC, fake_sign, reply, sizeof(reply)));
    return 0;
}

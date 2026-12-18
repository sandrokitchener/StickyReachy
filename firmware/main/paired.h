#pragma once
#include "esp_partition.h"
#include "esp_crc.h"

// Serialized by the desktop setup helper. Never embed user secrets in a build.
typedef struct {
    char magic[8], ssid[33], password[64], http[65], dxl[65], motion[65];
    uint32_t crc;
} sticky_profile_t;
_Static_assert(sizeof(sticky_profile_t) == 304, "Unexpected pairing format");
static sticky_profile_t pair_config;
#define STICK_LAN_SSID pair_config.ssid
#define STICK_LAN_PASSWORD pair_config.password
#define STICK_LAN_HTTP_TOKEN pair_config.http
#define STICK_LAN_DXL_TOKEN pair_config.dxl
#define STICK_MOTION_TOKEN pair_config.motion

static bool load_pair_config(void) {
    const esp_partition_t *part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, 0x40, "sticky");
    sticky_profile_t *p = &pair_config;
    return part && esp_partition_read(part, 0, p, sizeof(*p)) == ESP_OK &&
        !memcmp(p->magic, "STICKY01", 8) &&
        esp_crc32_le(0, (const uint8_t *)p, offsetof(sticky_profile_t, crc)) == p->crc &&
        p->ssid[0] && !p->ssid[32] && !p->password[63] && strlen(p->password) >= 8 &&
        strnlen(p->http, 65) == 64 && strnlen(p->dxl, 65) == 64 && strnlen(p->motion, 65) == 64;
}

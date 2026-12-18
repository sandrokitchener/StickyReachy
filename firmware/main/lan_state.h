#pragma once
#include <stdbool.h>
#include <stdint.h>

// Only a live association followed by a valid DHCP lease is usable. Every
// event invalidates the old epoch, including a reassignment of the same IP.
typedef struct {
    uint32_t address;
    unsigned generation;
    bool associated;
} lan_state_t;
enum lan_change { LAN_JOIN, LAN_LEAVE, LAN_GOT_IP, LAN_LOST_IP };

static lan_state_t lan_update(lan_state_t old, enum lan_change change, uint32_t address)
{
    if (change == LAN_JOIN) old.associated = true;
    if (change == LAN_LEAVE) old.associated = false;
    old.address = change == LAN_GOT_IP && old.associated ? address : 0;
    old.generation = ((old.generation + 2u) & ~1u) | (unsigned)(old.address != 0);
    return old;
}

/* Pure STA readiness and generation regression; no hardware or network. */
#include <assert.h>
#include "../main/lan_state.h"
int main(void)
{
    lan_state_t s={0};
    assert(!(s.generation&1u));
    lan_state_t stray=lan_update(s,LAN_GOT_IP,0x01020304u);
    assert(!(stray.generation&1u)); /* DHCP alone cannot establish link */
    unsigned before=stray.generation;
    s=lan_update(stray,LAN_JOIN,0);
    assert(s.associated && !(s.generation&1u) && s.generation!=before);
    before=s.generation;
    s=lan_update(s,LAN_GOT_IP,0);
    assert(!(s.generation&1u) && s.generation!=before); /* zero IP is not ready */
    before=s.generation;
    s=lan_update(s,LAN_GOT_IP,0x01020304u);
    assert(s.associated && (s.generation&1u) && s.address==0x01020304u && s.generation!=before);
    unsigned first=s.generation;
    s=lan_update(s,LAN_GOT_IP,0x01020304u);
    assert((s.generation&1u) && s.generation!=first); /* even same IP invalidates session */
    first=s.generation;
    s=lan_update(s,LAN_GOT_IP,0x05060708u);
    assert((s.generation&1u) && s.generation!=first && s.address==0x05060708u);
    first=s.generation;
    s=lan_update(s,LAN_LOST_IP,0);
    assert(s.associated && !(s.generation&1u) && s.generation!=first);
    first=s.generation;
    s=lan_update(s,LAN_GOT_IP,0x01020304u);
    assert((s.generation&1u) && s.generation!=first);
    first=s.generation;
    s=lan_update(s,LAN_LEAVE,0);
    assert(!s.associated && !(s.generation&1u) && s.generation!=first);
    first=s.generation;
    s=lan_update(s,LAN_JOIN,0);
    assert(s.associated && !(s.generation&1u) && s.generation!=first);
    first=s.generation;
    s=lan_update(s,LAN_GOT_IP,0x01020304u);
    assert((s.generation&1u) && s.generation!=first);
    return 0;
}

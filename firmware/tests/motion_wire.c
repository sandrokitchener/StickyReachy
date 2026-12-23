/* Wire validation tests: deterministic test MAC, no cryptographic claim. */
#include <assert.h>
#include <string.h>
#include "../main/motion_wire.h"

static bool fake_mac(void *ctx, const uint8_t *data, size_t n, uint8_t out[32])
{
    if (ctx) return false;
    uint32_t h = 2166136261u;
    for (size_t i=0; i<n; ++i) h = (h ^ data[i]) * 16777619u;
    for (unsigned i=0; i<32; ++i) { h = h * 1664525u + 1013904223u; out[i] = h >> 24; }
    return true;
}
static void u32le(uint8_t *p, uint32_t x) { for (int i=0;i<4;++i) p[i]=(uint8_t)(x>>(8*i)); }
static void auth(motion_wire_t *w, const uint8_t nonce[16], uint32_t now)
{
    const char prefix[]="STICKY-DXL/3\n";
    uint8_t bytes[sizeof(prefix)-1+20], mac[32];
    memcpy(bytes,prefix,sizeof(prefix)-1); memcpy(bytes+sizeof(prefix)-1,nonce,16);
    u32le(bytes+sizeof(prefix)-1+16,now);
    assert(fake_mac(NULL,bytes,sizeof(bytes),mac));
    assert(wire_auth(w,mac));
}
static size_t frame(uint8_t *out, const uint8_t nonce[16], uint32_t seq, uint32_t issued)
{
    uint8_t request[16]; size_t n=dxl_request(request,17,DXL_PING);
    out[0]=(uint8_t)n; out[1]=(uint8_t)(n>>8); u32le(out+2,seq); u32le(out+6,issued);
    memcpy(out+10,request,n);
    uint8_t signed_bytes[16+10+44]; memcpy(signed_bytes,nonce,16);
    memcpy(signed_bytes+16,out,10+n);
    assert(fake_mac(NULL,signed_bytes,16+10+n,out+10+n));
    return 10+n+32;
}
static void resume_proof(void)
{
    uint8_t owner[16]={7}, nonce[16]={8}, proof[32];
    uint8_t signed_bytes[sizeof(RESUME_HELLO)-1+20+16]=RESUME_HELLO;
    motion_wire_t w;
    wire_begin(&w,3,nonce,500,fake_mac,NULL);
    w.local=w.hold=true;
    w.resume_owner=owner;
    memcpy(signed_bytes+sizeof(RESUME_HELLO)-1,w.challenge,20);
    memcpy(signed_bytes+sizeof(RESUME_HELLO)-1+20,owner,16);
    assert(fake_mac(NULL,signed_bytes,sizeof signed_bytes,proof));
    assert(wire_auth(&w,proof));
    wire_begin(&w,4,nonce,500,fake_mac,NULL);
    w.local=w.hold=true;
    w.resume_owner=nonce;
    assert(!wire_auth(&w,proof));
}

int main(void)
{
    resume_proof();
    uint8_t nonce[16]={1}, other[16]={2}, data[96], mac[32]={0}; motion_stamp_t stamp;
    motion_wire_t w;
    wire_begin(&w,7,nonce,1000,fake_mac,NULL); auth(&w,nonce,1000);
    size_t n=frame(data,nonce,1,1001);
    assert(wire_verify(&w,1002,data,n,&stamp));
    assert(stamp.session==7 && stamp.sequence==1 && stamp.issued_ms==1001);
    assert(!wire_verify(&w,1002,data,n,&stamp)); /* replay closes */
    n=frame(data,nonce,2,1002); assert(!wire_verify(&w,1003,data,n,&stamp));
    wire_begin(&w,8,other,1100,fake_mac,NULL); auth(&w,other,1100);
    n=frame(data,nonce,1,1100); assert(!wire_verify(&w,1101,data,n,&stamp)); /* old session */
    wire_begin(&w,9,nonce,1200,fake_mac,NULL); auth(&w,nonce,1200);
    n=frame(data,nonce,1,1200); data[12]^=1; assert(!wire_verify(&w,1201,data,n,&stamp));
    wire_begin(&w,10,nonce,1300,fake_mac,NULL); auth(&w,nonce,1300);
    n=frame(data,nonce,1,1300); assert(!wire_verify(&w,1350,data,n,&stamp));
    wire_begin(&w,11,nonce,1400,fake_mac,NULL); auth(&w,nonce,1400);
    n=frame(data,nonce,1,1401); assert(!wire_verify(&w,1400,data,n,&stamp));
    wire_begin(&w,12,nonce,1500,fake_mac,NULL); auth(&w,nonce,1500);
    n=frame(data,nonce,1,1500); assert(!wire_verify(&w,1501,data,n-1,&stamp));
    wire_begin(&w,13,nonce,1600,fake_mac,NULL); assert(!wire_auth(&w,mac));
    wire_begin(&w,14,nonce,1700,fake_mac,(void*)1); assert(!wire_auth(&w,mac));
    wire_begin(&w,15,nonce,1800,fake_mac,NULL); auth(&w,nonce,1800);
    assert(!wire_auth(&w,mac));
    wire_begin(&w,16,nonce,1900,fake_mac,NULL); auth(&w,nonce,1900); wire_close(&w);
    n=frame(data,nonce,1,1900); assert(!wire_verify(&w,1901,data,n,&stamp));
    // The selected transport is part of the authenticated hello.
    uint8_t local[sizeof(LOCAL_HELLO)-1+20]=LOCAL_HELLO;
    wire_begin(&w,17,nonce,2000,fake_mac,NULL);
    memcpy(local+sizeof(LOCAL_HELLO)-1,w.challenge,20);
    assert(fake_mac(NULL,local,sizeof(local),mac));
    assert(!wire_auth(&w,mac));
    wire_begin(&w,18,nonce,2000,fake_mac,NULL);
    w.local=true;
    assert(wire_auth(&w,mac));
    n=frame(data,nonce,1,2001);
    assert(wire_verify(&w,2002,data,n,&stamp));
    return 0;
}

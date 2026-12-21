/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Exercise the GLINK byte order against an independent HMAC implementation. */
#include "../ShengChargeAuth.h"
#include <CommonCrypto/CommonHMAC.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void require(int ok, const char *message) {if (!ok) {fprintf(stderr, "%s\n", message); exit(1);}}
static uint32_t word(const uint8_t *p) {return (uint32_t)p[0] | (uint32_t)p[1]<<8 | (uint32_t)p[2]<<16 | (uint32_t)p[3]<<24;}
static void store(uint8_t *p, uint32_t value) {for (unsigned i=0;i<4;i++) p[i]=(uint8_t)(value>>(8*i));}
static void hmac(const uint8_t *key, uint32_t n, const uint8_t *message, uint32_t bytes, uint8_t digest[32]) {
    CCHmac(kCCHmacAlgSHA256, key, n, message, bytes, digest);
}
static void random_bytes(void *out, uint32_t bytes) {
    static uint8_t nonce;
    const uint8_t offset=bytes>1?++nonce:0;
    for (uint32_t i=0;i<bytes;i++) ((uint8_t *)out)[i]=(uint8_t)(17*i+offset);
}
static const uint8_t gauge_key[32] = {
    0x45,0xf0,0xf5,0xa0,0x23,0xb0,0x9a,0x74,0x37,0xd9,0xb8,0x5a,0x6e,0xa2,0x03,0x35,
    0x39,0x32,0x1d,0x54,0x37,0xb9,0x54,0x3f,0x3f,0x22,0x92,0xe0,0xc9,0x66,0xd6,0x75
};
static const uint8_t adapter_key[32] = {
    0x5c,0x4d,0x41,0x79,0xda,0x15,0x01,0xed,0x11,0x74,0x74,0x92,0xe2,0x60,0x83,0xd9,
    0x6b,0x8f,0xbc,0x73,0xc8,0x2e,0x7b,0xdf,0x5d,0x32,0x55,0xc2,0xa0,0x36,0xa1,0xdc
};
struct firmware {
    uint8_t gauge_challenge[2][32], adapter_challenge[16];
    uint32_t gauges, verified, pd_verified, vdm;
    int corrupt, non_xiaomi, svid_zeros, pdo2_zeros, host_role_seen, host_role_fail, require_host_for_svid, stall_vdm5;
    unsigned step, first_pdo2_step, first_host_step, first_svid_step;
    unsigned verified_writes, comp_writes, pd_mark_writes;
    uint64_t vdm4_match_ms, vdm5_write_ms, vdm5_match_ms, digest_read_ms;
};
static unsigned answer(struct firmware *f, const uint8_t *request, unsigned bytes, uint8_t *reply) {
    const uint32_t opcode=word(request+8), property=word(request+(bytes==24?16:12));
    memset(reply,0,52); store(reply,32778); store(reply+4,1); store(reply+8,opcode); store(reply+12,property);
    if (opcode==0x51) {
        if (property==1) memcpy(f->gauge_challenge[request[48]],request+16,32);
        else if (property==3 || property==0xa5) f->gauges|=property==3?1:2;
        else if (property>=0x0d && property<=0x11) {
            if (!(f->stall_vdm5 && property==0x11)) f->vdm=property-0x0c;
            if (property==0x10) {
                const uint8_t seed_wire[16]={0x05,0x77,0xe9,0xd6,0xf4,0xf5,0xc7,0x06,0x00,0x40,0x7a,0xdf,0xb8,0x67,0x74,0x8c};
                require(!memcmp(request+16,seed_wire,16),"MiPPS session seed word order differs from Linux");
            }
            if (property==0x11)
                for (unsigned i=0;i<16;i++) f->adapter_challenge[i]=request[16+(i&~3u)+3-(i&3u)];
        } else if (property==0x12) {f->verified=word(request+20); f->verified_writes++;}
        else if (property==0x13) f->comp_writes++;
        else if (property==0x14) f->vdm=8;
        else if (property==0x18) {f->pd_verified=word(request+20); f->pd_mark_writes++;}
        return 24;
    }
    if (property==1) {
        hmac(gauge_key,32,f->gauge_challenge[request[48]],32,reply+16); return 48;
    }
    if (property==0x11) {
        uint8_t message[20], digest[32];
        memcpy(message,f->adapter_challenge,16);
        memcpy(message+16,"\x12\x34\x56\x78",4);
        hmac(adapter_key,32,message,20,digest);
        if (f->corrupt) digest[0]^=1;
        for (unsigned i=0;i<16;i++) reply[16+i]=digest[(i&~3u)+3-(i&3u)];
        return 32;
    }
    uint32_t value=0;
    if (property==3) value=f->gauges&1;
    else if (property==0xa5) value=(f->gauges>>1)&1;
    else if (property==0x17) {
        if (!f->first_svid_step) f->first_svid_step=++f->step;
        if (f->require_host_for_svid && !f->host_role_seen) value=0;
        else if (f->svid_zeros>0) {f->svid_zeros--; value=0;}
        else value=f->non_xiaomi?0x8086:0x2717;
    } else if (property==0x19) {
        if (!f->first_pdo2_step) f->first_pdo2_step=++f->step;
        if (f->pdo2_zeros>0) {f->pdo2_zeros--; value=0;}
        else value=0x2d12c;
    } else if (property==0x1a) value=f->vdm;
    else if (property==0x16) value=0x12345678;
    store(reply+16,value); return 24;
}
static void complete(ShengChargeAuth *a, struct firmware *f, uint64_t *time) {
    unsigned guard=0; uint64_t now=*time;
    while (a->state!=ChargeDone && a->state!=ChargeFailed && guard++<500) {
        uint8_t request[52], reply[52];
        if (a->state==ChargeHostRole) {
            if (!f->first_host_step) f->first_host_step=++f->step;
            if (f->host_role_fail) {
                a->host_ready=-95;
            } else {
                a->host_ready=1; f->host_role_seen=1;
            }
        }
        if (now<a->due_ms) now=a->due_ms;
        unsigned bytes=sheng_charge_auth_next(a,now,request);
        if (!bytes) {now++; continue;}
        if (a->opcode==0x51 && a->property==0x11) f->vdm5_write_ms=now;
        if (a->opcode==0x50 && a->property==0x11) f->digest_read_ms=now;
        unsigned n=answer(f,request,bytes,reply);
        if (a->opcode==0x50 && a->property==0x1a) {
            const uint32_t v=word(reply+16);
            if (v==4 && !f->vdm4_match_ms) f->vdm4_match_ms=now;
            if (v==5 && !f->vdm5_match_ms) f->vdm5_match_ms=now;
        }
        if (guard==1) {
            const uint32_t orig_prop=word(reply+12);
            store(reply+12,orig_prop==3?0xa5:3);
            require(!sheng_charge_auth_receive(a,reply,n,now) && a->pending,"Unrelated GLINK answer consumed the authentication request");
            store(reply+12,orig_prop);
        }
        require(sheng_charge_auth_receive(a,reply,n,now),"Authentication reply was not accepted");
    }
    require(guard<500 && f->gauges==3,"Fuel-gauge authentication did not complete");
    require(f->pd_verified==(uint32_t)(!f->corrupt && !f->non_xiaomi && !f->stall_vdm5) && f->verified==f->pd_verified,
            "Adapter authentication published an incorrect verification result");
    require(a->state==(uint32_t)((f->corrupt || f->stall_vdm5)?ChargeFailed:ChargeDone),"Authentication did not reach its expected final state");
    *time=now;
}
static void run(struct firmware *f) {
    ShengChargeAuth a;
    const ShengChargeCrypto crypto={random_bytes,hmac};
    sheng_charge_auth_init(&a,&crypto); sheng_charge_auth_observe(&a,1,8,0);
    uint64_t now=0;
    complete(&a,f,&now);
    sheng_charge_auth_observe(&a,0,0,now);
    sheng_charge_auth_observe(&a,1,1,now);
    require(!a.online && !a.pending,"Reconnecting to a computer retained the prior PD authentication");
}
static void reconnect(void) {
    ShengChargeAuth a;
    const ShengChargeCrypto crypto={random_bytes,hmac};
    struct firmware old={0}, replacement={.non_xiaomi=1};
    uint8_t request[52], reply[52], ordinary[24]={0}; uint64_t now=0;
    sheng_charge_auth_init(&a,&crypto); sheng_charge_auth_observe(&a,1,8,now);
    while (a.state!=ChargeGaugeDigest || !a.pending) {
        if (now<a.due_ms) now=a.due_ms;
        unsigned n=sheng_charge_auth_next(&a,now,request);
        if (!n) continue;
        if (a.state==ChargeGaugeDigest) break;
        unsigned bytes=answer(&old,request,n,reply);
        sheng_charge_auth_receive(&a,reply,bytes,now);
    }
    store(ordinary,32778); store(ordinary+4,1); store(ordinary+8,0x50); store(ordinary+12,3); store(ordinary+16,1);
    require(!sheng_charge_auth_receive(&a,ordinary,sizeof ordinary,now) && a.pending,
            "A normal battery property response consumed a pending gauge digest");
    ShengChargeAuth short_reply=a;
    store(ordinary+12,1);
    sheng_charge_auth_receive(&short_reply,ordinary,sizeof ordinary,now);
    require(!short_reply.gauge_verified && short_reply.state!=ChargeGaugeMark,
            "A scalar acknowledgement was accepted as a fuel-gauge digest");
    unsigned bytes=answer(&old,request,52,reply);
    sheng_charge_auth_reconnect(&a,now); sheng_charge_auth_observe(&a,1,8,now);
    require(!sheng_charge_auth_next(&a,now,request),"Replacement attachment bypassed an outstanding GLINK exchange");
    sheng_charge_auth_receive(&a,reply,bytes,now);
    require(!a.pending && !a.gauge_verified && !a.adapter_verified,
            "Retired digest reply authenticated the replacement attachment");
    complete(&a,&replacement,&now);
    // A second PD source is reported connected without an intermediate offline
    // battery sample. A new connector generation must run authentication again.
    struct firmware second={0};
    sheng_charge_auth_reconnect(&a,now); sheng_charge_auth_observe(&a,1,8,now);
    complete(&a,&second,&now);
    require(a.generation==3 && a.adapter_verified,"PD-to-PD replacement did not authenticate the new source");
    // Retiring a request that never answers releases its slot at the existing
    // timeout, while preserving the replacement attachment's unverified state.
    sheng_charge_auth_reconnect(&a,now); sheng_charge_auth_observe(&a,1,8,now);
    sheng_charge_auth_next(&a,now,request);
    sheng_charge_auth_reconnect(&a,now); sheng_charge_auth_observe(&a,1,8,now);
    sheng_charge_auth_timeout(&a,now+2000);
    require(!a.pending && !a.gauge_verified && !a.adapter_verified,
            "Retired request timeout retained an authenticated attachment");
    unsigned requests=0;
    unsigned rounds=0;
    while (a.state!=ChargeFailed && rounds++<100) {
        if (now<a.due_ms) now=a.due_ms;
        if (sheng_charge_auth_next(&a,now,request)) {
            now+=2000; sheng_charge_auth_timeout(&a,now); requests++;
        }
    }
    require(a.state==ChargeFailed && !a.gauge_verified && !a.adapter_verified && requests<100,
            "Unresponsive GLINK did not end authentication without publishing verification");
}
static void delayed_svid_and_throttle(void) {
    ShengChargeAuth a;
    const ShengChargeCrypto crypto={random_bytes,hmac};
    // Exact Xiaomi 120W behavior: PDO2 (0x2d12c) is valid, SVID is 0 until after DR_Swap to host role,
    // plus 2 delayed zero reads of SVID and 1 delayed zero read of PDO2.
    struct firmware delayed={.svid_zeros=2, .pdo2_zeros=1, .require_host_for_svid=1};
    sheng_charge_auth_init(&a,&crypto); sheng_charge_auth_observe(&a,1,6,0);
    uint64_t now=0;
    complete(&a,&delayed,&now);
    require(delayed.host_role_seen && a.adapter_verified==1 && a.retries==3,
            "Host-role-first Xiaomi 120W flow did not authenticate after delayed PDO2/SVID");
    require(delayed.first_pdo2_step>0 && delayed.first_host_step>delayed.first_pdo2_step &&
            delayed.first_svid_step>delayed.first_host_step,
            "PR #166 ordering violated: expected PDO2 before Host/DFP before SVID discovery");
    // Diagnostic refresh must be throttled for 30 s after ChargeDone.
    uint8_t request[52];
    sheng_charge_auth_observe(&a,1,6,now+1000);
    require(sheng_charge_auth_next(&a,now+1000,request)==0,"Diagnostics re-ran before 30 s throttle window");
    // Wake refresh clears the 30 s diagnostic throttle when due_ms is pulled forward.
    ShengChargeAuth wake_copy=a;
    wake_copy.due_ms=now+1000;
    require(sheng_charge_auth_next(&wake_copy,now+1000,request)==24 && wake_copy.state==ChargeDiagnostics,
            "Wake refresh did not trigger immediate diagnostics");
    require(sheng_charge_auth_next(&a,now+30000,request)==24,"Diagnostics did not run after 30 s throttle window");
    // Permanent PDO2==0 (e.g. Mac/PC 5V port) must stop cleanly without requesting host role.
    struct firmware no_pdo2={.pdo2_zeros=100, .non_xiaomi=1};
    sheng_charge_auth_init(&a,&crypto); sheng_charge_auth_observe(&a,1,6,0);
    now=0;
    complete(&a,&no_pdo2,&now);
    require(!no_pdo2.host_role_seen && !a.adapter_verified && a.retries==SHENG_CHARGE_PDO2_MAX_RETRIES && a.state==ChargeDone,
            "Zero PDO2 partner unexpectedly requested host role or failed to converge");
    // Permanent SVID==0 after host role must stop cleanly after bounded retries.
    struct firmware no_svid={.svid_zeros=100, .non_xiaomi=1};
    sheng_charge_auth_init(&a,&crypto); sheng_charge_auth_observe(&a,1,6,0);
    now=0;
    complete(&a,&no_svid,&now);
    require(no_svid.host_role_seen && !a.adapter_verified && a.retries==SHENG_CHARGE_SVID_MAX_RETRIES && a.state==ChargeDone,
            "Permanent SVID=0 did not stop cleanly after bounded retries");
    // Cold-plug late PDO2 (12 zero polls = 6 s) + late SVID (8 zero polls = 4 s) must now authenticate!
    struct firmware cold_plug={.pdo2_zeros=12, .svid_zeros=8, .require_host_for_svid=1};
    sheng_charge_auth_init(&a,&crypto); sheng_charge_auth_observe(&a,1,8,0);
    now=0;
    complete(&a,&cold_plug,&now);
    require(cold_plug.host_role_seen && a.adapter_verified==1 && a.retries==20 && a.state==ChargeDone,
            "Extended cold-plug PDO2/SVID retry window failed to authenticate Xiaomi PD charger");
    // Wake while online && !adapter_verified re-runs adapter auth cleanly without resetting gauge verification.
    struct firmware wake_recover={.pdo2_zeros=100, .non_xiaomi=1, .require_host_for_svid=1};
    sheng_charge_auth_init(&a,&crypto); sheng_charge_auth_observe(&a,1,6,0);
    now=0;
    complete(&a,&wake_recover,&now);
    require(a.gauge_verified==3 && a.adapter_verified==0 && a.state==ChargeDone,
            "Initial unverified PD state unexpected before wake");
    wake_recover.non_xiaomi=0; wake_recover.pdo2_zeros=0; wake_recover.svid_zeros=0;
    sheng_charge_auth_wake(&a, now+1000);
    require(a.state==ChargeAdapterCheck && !(a.diagnostic_valid & (1u << ChargePdo2)) && a.due_ms==now+1200,
            "Wake did not restart ChargeAdapterCheck for unverified online PD");
    complete(&a,&wake_recover,&now);
    require(a.adapter_verified==1 && wake_recover.pd_verified==1 && a.state==ChargeDone,
            "Post-wake adapter re-authentication did not verify Xiaomi PD charger");
    // Wake while already verified only refreshes diagnostics without redoing full VDM handshake.
    sheng_charge_auth_wake(&a, now+500);
    require(a.state==ChargeDone && a.due_ms==now+500,
            "Wake on already-verified adapter unexpectedly restarted auth");
    require(sheng_charge_auth_next(&a, now+500, request)==24 && a.state==ChargeDiagnostics,
            "Wake on verified adapter did not refresh diagnostics");
    // (a) Xiaomi 67W charger rejecting DR_Swap (-95) with SVID=0x2717: must degrade to SVID discovery,
    // honor 500 ms post-match settle for VDM 4->5 and 5->digest, and complete Mi-PPS auth.
    struct firmware xiaomi_67w={.gauges=3, .host_role_fail=1};
    sheng_charge_auth_init(&a,&crypto); sheng_charge_auth_observe(&a,1,8,0);
    now=0;
    complete(&a,&xiaomi_67w,&now);
    require(!xiaomi_67w.host_role_seen && xiaomi_67w.first_host_step>0 &&
            xiaomi_67w.first_svid_step>xiaomi_67w.first_host_step &&
            xiaomi_67w.vdm4_match_ms>0 && xiaomi_67w.vdm5_write_ms>=xiaomi_67w.vdm4_match_ms+500 &&
            xiaomi_67w.vdm5_match_ms>0 && xiaomi_67w.digest_read_ms>=xiaomi_67w.vdm5_match_ms+500 &&
            a.adapter_verified==1 && xiaomi_67w.pd_verified==1 && a.result==0 && a.state==ChargeDone,
            "Xiaomi 67W DR_Swap (-95) degraded auth or 500 ms post-match settle failed");
    // (b) VDM cmd 5 timeout (VdmState stays at 4): must record last_result=0x154, result=-60,
    // and execute clean closeout 0x12=0 -> 0x13=0 -> 0x18=0 so ADSP charge pump stays intact.
    struct firmware vdm5_stall={.gauges=3, .host_role_fail=1, .stall_vdm5=1};
    sheng_charge_auth_init(&a,&crypto); sheng_charge_auth_observe(&a,1,8,0);
    now=0;
    complete(&a,&vdm5_stall,&now);
    require(vdm5_stall.verified_writes==1 && vdm5_stall.comp_writes==1 && vdm5_stall.pd_mark_writes==1 &&
            vdm5_stall.verified==0 && vdm5_stall.pd_verified==0 && a.adapter_verified==0 &&
            a.result==-60 && a.last_result==(int32_t)(0x100u | (5u << 4) | 4u) && a.state==ChargeFailed,
            "VDM cmd 5 timeout did not perform 0x12/0x13/0x18 closeout or preserve VdmState diagnostic");
}
int main(void) {
    struct firmware authentic={.require_host_for_svid=1}, mismatch={.corrupt=1, .require_host_for_svid=1}, standard_pps={.non_xiaomi=1};
    run(&authentic); run(&mismatch); run(&standard_pps);
    reconnect();
    delayed_svid_and_throttle();
    puts("PASS charge authentication: Linux word order, HMAC, PPS, host-role-before-SVID, replacement sources, delayed retry and diagnostic throttle");
}

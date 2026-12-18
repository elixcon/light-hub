/* Host unit tests for the native single-chip IEEE 802.15.4 Radio Multiplexer
 * routing, PAN parsing, and channel-locking policies. */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#define ZBC_HOST_TEST 1
#include "radio-mux.inc"

static int checks = 0;

static void check(bool cond, const char *msg)
{
    checks++;
    if (!cond) {
        fprintf(stderr, "FAIL: %s\n", msg);
        exit(1);
    }
}

/* Helper to construct an 802.15.4 FCF byte pair.
 * ftype: 0=beacon, 1=data, 2=ack, 3=cmd
 * pan_comp: 0 or 1
 * dst_mode / src_mode: 0=none, 2=short, 3=ext
 * ver: 0=2003, 1=2006, 2=2015
 * seq_supp: 0 or 1 (v2 only) */
static void make_fcf(uint8_t out[2], uint8_t ftype, bool pan_comp,
                     uint8_t dst_mode, uint8_t ver, uint8_t src_mode, bool seq_supp)
{
    out[0] = (uint8_t)((ftype & 0x07u) | (pan_comp ? 0x40u : 0u));
    out[1] = (uint8_t)((seq_supp ? 0x01u : 0u) |
                       ((dst_mode & 0x03u) << 2) |
                       ((ver & 0x03u) << 4) |
                       ((src_mode & 0x03u) << 6));
}

static void test_pan_parsing(void)
{
    uint16_t pan = 0;
    bool has_pan = false, is_beacon = false;

    /* 1. Zigbee v1 Data frame (short dst + short src, PAN compression=1) */
    uint8_t zb_data[16] = { 13 };
    make_fcf(&zb_data[1], 1, true, 2, 1, 2, false);
    zb_data[3] = 0x42; /* seq */
    zb_data[4] = 0x34; zb_data[5] = 0x12; /* dst PAN 0x1234 */
    zb_data[6] = 0x00; zb_data[7] = 0x00; /* dst short */
    mux_parse_frame_pan(zb_data, &pan, &has_pan, &is_beacon);
    check(has_pan && pan == 0x1234 && !is_beacon, "v1 data dst PAN 0x1234");

    /* 2. Broadcast PAN Data frame (0xFFFF) */
    zb_data[4] = 0xFF; zb_data[5] = 0xFF;
    mux_parse_frame_pan(zb_data, &pan, &has_pan, &is_beacon);
    check(has_pan && pan == 0xFFFF && !is_beacon, "v1 broadcast PAN 0xFFFF");

    /* 3. Beacon frame (dst_mode=none, src_mode=short, pan_comp=0 -> src PAN) */
    uint8_t beacon[16] = { 11 };
    make_fcf(&beacon[1], 0, false, 0, 0, 2, false);
    beacon[3] = 0x01; /* seq */
    beacon[4] = 0xCD; beacon[5] = 0xAB; /* src PAN 0xABCD */
    mux_parse_frame_pan(beacon, &pan, &has_pan, &is_beacon);
    check(has_pan && pan == 0xABCD && is_beacon, "v0 beacon src PAN 0xABCD");

    /* 4. Thread 1.2 (v2015) Data frame with ext dst + ext src, pan_comp=0 (dst PAN present) */
    uint8_t ot_ext[24] = { 23 };
    make_fcf(&ot_ext[1], 1, false, 3, 2, 3, false);
    ot_ext[3] = 0x77; /* seq */
    ot_ext[4] = 0xEF; ot_ext[5] = 0xBE; /* dst PAN 0xBEEF */
    mux_parse_frame_pan(ot_ext, &pan, &has_pan, &is_beacon);
    check(has_pan && pan == 0xBEEF && !is_beacon, "v2 ext+ext pan_comp=0 dst PAN 0xBEEF");

    /* 5. Thread 1.2 (v2015) Data frame with ext dst + ext src, pan_comp=1 (no PAN) */
    make_fcf(&ot_ext[1], 1, true, 3, 2, 3, false);
    mux_parse_frame_pan(ot_ext, &pan, &has_pan, &is_beacon);
    check(!has_pan && !is_beacon, "v2 ext+ext pan_comp=1 no PAN");

    /* 6. Thread 1.2 (v2015) Data frame with seq suppressed, short dst + short src, pan_comp=1 */
    uint8_t ot_noseq[16] = { 12 };
    make_fcf(&ot_noseq[1], 1, true, 2, 2, 2, true);
    ot_noseq[3] = 0xAA; ot_noseq[4] = 0x55; /* dst PAN right after FCF (no seq!) */
    mux_parse_frame_pan(ot_noseq, &pan, &has_pan, &is_beacon);
    check(has_pan && pan == 0x55AA && !is_beacon, "v2 seq-suppressed dst PAN 0x55AA");

    /* 7. ACK frame -> ignored (has_pan=false) */
    uint8_t ack[6] = { 5 };
    make_fcf(&ack[1], 2, false, 0, 1, 0, false);
    mux_parse_frame_pan(ack, &pan, &has_pan, &is_beacon);
    check(!has_pan && !is_beacon, "ACK frame returns no PAN");

    /* 8. Short/truncated/NULL frames -> safe */
    uint8_t tiny[3] = { 2, 0x41, 0x88 };
    mux_parse_frame_pan(tiny, &pan, &has_pan, &is_beacon);
    check(!has_pan, "short frame safe");
    mux_parse_frame_pan(NULL, &pan, &has_pan, &is_beacon);
    check(!has_pan, "NULL frame safe");
}

static void test_rx_routing(void)
{
    const uint16_t pans[2]  = { 0xBEEF, 0x1234 }; /* OT=0xBEEF, ZB=0x1234 */
    const bool en_both[2]   = { true, true };
    const bool en_zb_only[2]= { false, true };
    const bool prom_none[2] = { false, false };
    const bool prom_ot[2]   = { true, false };

    /* HW multipan exact match -> only matched client */
    check(mux_route_rx_mask(0, true, 0xBEEF, false, pans, en_both, prom_none) == 0x01,
          "mpf=0 routes strictly to OT");
    check(mux_route_rx_mask(1, true, 0x1234, false, pans, en_both, prom_none) == 0x02,
          "mpf=1 routes strictly to ZB");

    /* HW multipan exact match with peer promiscuous -> both */
    check(mux_route_rx_mask(1, true, 0x1234, false, pans, en_both, prom_ot) == 0x03,
          "mpf=1 with OT promisc routes to both");

    /* Unicast/broadcast with mpf=MAX and specific PAN -> matching client only */
    check(mux_route_rx_mask(4, true, 0xBEEF, false, pans, en_both, prom_none) == 0x01,
          "broadcast addr on OT PAN routes only to OT");
    check(mux_route_rx_mask(4, true, 0x1234, false, pans, en_both, prom_none) == 0x02,
          "broadcast addr on ZB PAN routes only to ZB");

    /* Broadcast PAN 0xFFFF -> fan-out to all enabled clients */
    check(mux_route_rx_mask(4, true, 0xFFFF, false, pans, en_both, prom_none) == 0x03,
          "broadcast PAN 0xFFFF fans out to both");
    check(mux_route_rx_mask(4, true, 0xFFFF, false, pans, en_zb_only, prom_none) == 0x02,
          "broadcast PAN 0xFFFF only hits enabled client");

    /* No PAN (e.g. v2 ext+ext pan_comp=1) -> fan-out to enabled clients */
    check(mux_route_rx_mask(4, false, 0xFFFF, false, pans, en_both, prom_none) == 0x03,
          "no-PAN frame fans out to enabled clients");

    /* Foreign non-beacon PAN -> dropped unless promiscuous or scanning (0xFFFF) */
    check(mux_route_rx_mask(4, true, 0x9999, false, pans, en_both, prom_none) == 0x00,
          "foreign non-beacon PAN dropped");
    const uint16_t pans_scan[2] = { 0xBEEF, 0xFFFF };
    check(mux_route_rx_mask(4, true, 0x9999, false, pans_scan, en_both, prom_none) == 0x02,
          "foreign PAN delivered to scanning client (PAN=0xFFFF)");

    /* Foreign beacon -> delivered to enabled clients for scan discovery */
    check(mux_route_rx_mask(4, true, 0x9999, true, pans, en_both, prom_none) == 0x03,
          "foreign beacon reaches enabled clients");
}

static void test_channel_policy(void)
{
    /* Unlocked: either stack can change channel */
    check(mux_channel_should_apply_hw(MUX_CLIENT_ZB, 15, 0, 0, 0, false), "unlocked ZB ch15");
    check(mux_channel_should_apply_hw(MUX_CLIENT_OT, 20, 0, 0, 0, false), "unlocked OT ch20");
    check(!mux_channel_should_apply_hw(MUX_CLIENT_OT, 10, 0, 0, 0, false), "invalid ch10 rejected");
    check(!mux_channel_should_apply_hw(MUX_CLIENT_ZB, 27, 0, 0, 0, false), "invalid ch27 rejected");

    /* Locked to ch 15: off-channel rejected for both, ch 15 allowed */
    check(mux_channel_should_apply_hw(MUX_CLIENT_OT, 15, 15, 0, 0, false), "locked OT ch15 ok");
    check(!mux_channel_should_apply_hw(MUX_CLIENT_OT, 25, 15, 0, 0, false), "locked OT ch25 virtualized");
    check(!mux_channel_should_apply_hw(MUX_CLIENT_ZB, 11, 15, 0, 0, false), "locked ZB ch11 virtualized");

    /* Coordinated transition 15 -> 20: both 15 and 20 allowed, 25 blocked */
    check(mux_channel_should_apply_hw(MUX_CLIENT_OT, 20, 15, 15, 20, false), "transition new ch20 ok");
    check(mux_channel_should_apply_hw(MUX_CLIENT_ZB, 15, 15, 15, 20, false), "transition old ch15 ok");
    check(!mux_channel_should_apply_hw(MUX_CLIENT_OT, 25, 15, 15, 20, false), "transition unrelated ch25 blocked");

    /* Survey mode: ZB owns HW channel freely, OT blocked from retuning HW */
    check(mux_channel_should_apply_hw(MUX_CLIENT_ZB, 26, 15, 0, 0, true), "survey ZB ch26 allowed");
    check(!mux_channel_should_apply_hw(MUX_CLIENT_OT, 15, 15, 0, 0, true), "survey OT blocked from retuning HW");

    /* TX channel match check */
    check(mux_tx_channel_matches_hw(15, 15), "matching ch allows TX");
    check(!mux_tx_channel_matches_hw(15, 22), "OT on ch15 while HW surveys ch22 blocks TX");
    check(mux_tx_channel_matches_hw(0, 15), "unset client_ch allows TX");
}

static void test_turns(void)
{
    mux_turns_t t = { 0 };

    /* One waits: it is next, and asking again changes nothing. */
    mux_turns_join(&t, MUX_CLIENT_ZB);
    check(t.waiting == 0x02 && t.first == MUX_CLIENT_ZB, "ZB alone is next");
    mux_turns_join(&t, MUX_CLIENT_ZB);
    check(t.waiting == 0x02 && t.first == MUX_CLIENT_ZB, "ZB waits once");

    /* Both wait: first come, first served, also when the first asks again. */
    mux_turns_join(&t, MUX_CLIENT_OT);
    check(t.waiting == 0x03 && t.first == MUX_CLIENT_ZB, "ZB asked first");
    mux_turns_join(&t, MUX_CLIENT_ZB);
    check(t.first == MUX_CLIENT_ZB, "a replaced frame keeps its turn");
    mux_turns_leave(&t, MUX_CLIENT_ZB);
    check(t.waiting == 0x01 && t.first == MUX_CLIENT_OT, "then OT");

    /* A busy ZB queues behind a waiting OT every time: they alternate. */
    for (int i = 0; i < 4; i++) {
        mux_turns_join(&t, MUX_CLIENT_ZB);
        check(t.first == MUX_CLIENT_OT, "OT is not starved");
        mux_turns_leave(&t, MUX_CLIENT_OT);
        mux_turns_join(&t, MUX_CLIENT_OT);
        check(t.first == MUX_CLIENT_ZB, "ZB is not starved");
        mux_turns_leave(&t, MUX_CLIENT_ZB);
    }

    /* Leaving out of turn (a client switched off), waiting or not. */
    mux_turns_join(&t, MUX_CLIENT_ZB);
    mux_turns_leave(&t, MUX_CLIENT_ZB);
    check(t.waiting == 0x01 && t.first == MUX_CLIENT_OT, "the second one leaving keeps the first's turn");
    mux_turns_leave(&t, MUX_CLIENT_ZB);
    check(t.waiting == 0x01 && t.first == MUX_CLIENT_OT, "leaving without waiting changes no turn");
    mux_turns_leave(&t, MUX_CLIENT_OT);
    check(t.waiting == 0, "nobody waits");
    mux_turns_join(&t, MUX_CLIENT_OT);
    check(t.waiting == 0x01 && t.first == MUX_CLIENT_OT, "OT alone is next");
}

int main(void)
{
    test_pan_parsing();
    test_rx_routing();
    test_channel_policy();
    test_turns();
    printf("test_radio_mux all %d checks passed\n", checks);
    return 0;
}

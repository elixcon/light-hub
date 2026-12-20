/* Host tests for Matter Switch (0x003B) remote decoder (main/matter_switch.c), and
 * for which endpoint's buttons a wheel's channels are for (main/mremote_db.c). */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "matter_switch.h"
#include "mremote-types.inc"
#include "mremote-channels.inc"

static int s_checks = 0;

static void check(bool cond, const char *what)
{
    s_checks++;
    if (!cond) {
        fprintf(stderr, "FAIL: %s\n", what);
        exit(1);
    }
}

static void test_bilresa_dual_button(void)
{
    /* BILRESA E2489: MS | MSR | MSL | MSM, MultiPressMax = 2 */
    const uint32_t f = MATTER_SW_FEAT_MS | MATTER_SW_FEAT_MSR | MATTER_SW_FEAT_MSL | MATTER_SW_FEAT_MSM;
    const uint8_t  m = 2;
    check(!matter_switch_is_scroll(f, m), "E2489 button is not a scroll wheel");

    matter_switch_node_t st = { 0 };
    bool quiet = false;
    uint8_t notches = 0;

    /* Initial subscription priming suppresses stale buffered events while
     * recording the highest EventNumber. */
    check(matter_switch_decode(&st, 1, MATTER_SW_EV_MULTI_PRESS_COMPLETE, 1, 10, true, f, m, &quiet, &notches) == ZB_REMOTE_NONE,
          "priming ignores historical press");
    check(st.has_last_event && st.last_event_num == 10, "priming records last EventNumber");

    /* Re-delivered stale event is deduplicated. */
    check(matter_switch_decode(&st, 1, MATTER_SW_EV_MULTI_PRESS_COMPLETE, 1, 10, false, f, m, &quiet, &notches) == ZB_REMOTE_NONE,
          "duplicate EventNumber 10 ignored");
    check(matter_switch_decode(&st, 1, MATTER_SW_EV_MULTI_PRESS_COMPLETE, 1, 9, false, f, m, &quiet, &notches) == ZB_REMOTE_NONE,
          "older EventNumber 9 ignored");

    /* Single press sequence: InitialPress -> ShortRelease -> MultiPressComplete(1). */
    check(matter_switch_decode(&st, 1, MATTER_SW_EV_INITIAL_PRESS, 0, 11, false, f, m, &quiet, &notches) == ZB_REMOTE_IGNORED,
          "InitialPress ignored on MSM button");
    check(matter_switch_decode(&st, 1, MATTER_SW_EV_SHORT_RELEASE, 0, 12, false, f, m, &quiet, &notches) == ZB_REMOTE_IGNORED,
          "ShortRelease ignored on MSM button (no double-fire)");
    check(matter_switch_decode(&st, 1, MATTER_SW_EV_MULTI_PRESS_COMPLETE, 1, 13, false, f, m, &quiet, &notches) == ZB_REMOTE_SINGLE,
          "MultiPressComplete(1) emits SINGLE");

    /* Double press sequence: InitialPress -> MultiPressOngoing(2) -> MultiPressComplete(2). */
    check(matter_switch_decode(&st, 1, MATTER_SW_EV_INITIAL_PRESS, 0, 14, false, f, m, &quiet, &notches) == ZB_REMOTE_IGNORED,
          "double press InitialPress ignored");
    check(matter_switch_decode(&st, 1, MATTER_SW_EV_MULTI_PRESS_ONGOING, 2, 15, false, f, m, &quiet, &notches) == ZB_REMOTE_IGNORED,
          "MultiPressOngoing ignored on button");
    check(matter_switch_decode(&st, 1, MATTER_SW_EV_MULTI_PRESS_COMPLETE, 2, 16, false, f, m, &quiet, &notches) == ZB_REMOTE_DOUBLE,
          "MultiPressComplete(2) emits DOUBLE");

    /* Triple press (e.g. E2490 wheel click with MultiPressMax >= 3). */
    check(matter_switch_decode(&st, 1, MATTER_SW_EV_MULTI_PRESS_COMPLETE, 3, 17, false, f, 3, &quiet, &notches) == ZB_REMOTE_TRIPLE,
          "MultiPressComplete(3) emits TRIPLE");

    /* Long press & release on ep 2 (bottom button). */
    check(matter_switch_decode(&st, 2, MATTER_SW_EV_INITIAL_PRESS, 0, 18, false, f, m, &quiet, &notches) == ZB_REMOTE_IGNORED,
          "ep 2 InitialPress ignored");
    check(matter_switch_decode(&st, 2, MATTER_SW_EV_LONG_PRESS, 0, 19, false, f, m, &quiet, &notches) == ZB_REMOTE_HOLD,
          "ep 2 LongPress emits HOLD");
    check(matter_switch_decode(&st, 2, MATTER_SW_EV_LONG_RELEASE, 0, 20, false, f, m, &quiet, &notches) == ZB_REMOTE_RELEASE,
          "ep 2 LongRelease emits RELEASE");
}

static void test_bilresa_scroll_wheel(void)
{
    /* BILRESA E2490 scroll CW/CCW endpoints: MS | MSM, no MSL, MultiPressMax = 18. */
    const uint32_t f = MATTER_SW_FEAT_MS | MATTER_SW_FEAT_MSM;
    const uint8_t  m = 18;
    check(matter_switch_is_scroll(f, m), "E2490 CW/CCW endpoint detected as scroll");
    /* A normal button with MSL even if MultiPressMax is high is NOT a scroll wheel. */
    check(!matter_switch_is_scroll(f | MATTER_SW_FEAT_MSL, 10), "MSL switch is not scroll");

    matter_switch_node_t st = { 0 };
    bool quiet = false;
    uint8_t notches = 0;

    uint64_t num = 0;
/* One event on `ep`: the notches it adds, or -1 when it is no turn. */
#define TURN(ep, ev, count) \
    (matter_switch_decode(&st, ep, MATTER_SW_EV_##ev, count, ++num, false, f, m, &quiet, &notches) == ZB_REMOTE_TURN \
         ? (int)notches : -1)

    /* A notch at once, then the running count of all of them: each counts once. */
    check(TURN(2, INITIAL_PRESS, 0) == 1, "the first notch is passed on at once");
    check(!quiet, "and is NOT quiet (appears in capture ring)");
    check(TURN(2, SHORT_RELEASE, 0) == -1, "its release is nothing");
    check(TURN(2, MULTI_PRESS_ONGOING, 5) == 4, "a count of 5 adds the other four");
    check(quiet, "what follows IS quiet");
    check(TURN(2, INITIAL_PRESS, 0) == 1, "a notch within the sequence is passed on at once too");
    check(TURN(2, INITIAL_PRESS, 0) == 1, "and another");
    check(TURN(2, MULTI_PRESS_ONGOING, 6) == -1, "a count that has only one of them adds nothing");
    check(TURN(2, MULTI_PRESS_ONGOING, 9) == 2, "the next takes the other off: 9 in all");
    check(TURN(2, MULTI_PRESS_COMPLETE, 9) == -1 && notches == 0, "the end adds nothing the count had");

    /* The end carries what no count had, and the next sequence starts from nothing. */
    check(TURN(2, INITIAL_PRESS, 0) == 1 && !quiet, "a new sequence is not quiet");
    check(TURN(2, MULTI_PRESS_COMPLETE, 4) == 3, "its end brings the rest");
    check(TURN(3, MULTI_PRESS_COMPLETE, 3) == 3 && !quiet, "an end alone brings all of it");

    /* The two ways are counted apart. */
    check(TURN(1, INITIAL_PRESS, 0) == 1 && TURN(2, INITIAL_PRESS, 0) == 1, "both ways at once");
    check(TURN(1, MULTI_PRESS_ONGOING, 3) == 2 && TURN(2, MULTI_PRESS_ONGOING, 2) == 1, "each has its own count");
    check(TURN(1, MULTI_PRESS_COMPLETE, 3) == -1 && TURN(2, MULTI_PRESS_COMPLETE, 2) == -1, "and its own end");

    /* An end that was lost: a count below the last one is a new sequence. */
    check(TURN(1, MULTI_PRESS_ONGOING, 7) == 7, "a lost InitialPress is made up for");
    check(TURN(1, INITIAL_PRESS, 0) == 1, "the next sequence's first notch");
    check(TURN(1, MULTI_PRESS_ONGOING, 3) == 2, "counts from nothing again");
    check(TURN(1, MULTI_PRESS_COMPLETE, 3) == -1, "and ends");

    /* A count that says nothing: 0 is past MultiPressMax, more than that is wrong. */
    check(TURN(1, INITIAL_PRESS, 0) == 1 && TURN(1, MULTI_PRESS_ONGOING, 19) == -1, "above the maximum is not believed");
    check(TURN(1, MULTI_PRESS_COMPLETE, 0) == -1, "nor is 0, but it ends the sequence");
    check(TURN(1, MULTI_PRESS_COMPLETE, 18) == 18, "so that the next starts from nothing");

    /* Twice the same event, and what comes while the subscription is set up. */
    num--;
    check(TURN(1, MULTI_PRESS_COMPLETE, 18) == -1, "an event that comes again adds nothing");
    check(matter_switch_decode(&st, 1, MATTER_SW_EV_INITIAL_PRESS, 0, ++num, true, f, m, &quiet, &notches) == ZB_REMOTE_NONE &&
              notches == 0, "old turns are not made up for at a restart");
#undef TURN

    /* More endpoints than are kept track of. */
    matter_switch_node_t full = { .scroll_count = MATTER_SW_TRACK_EPS };
    check(matter_switch_decode(&full, 1, MATTER_SW_EV_INITIAL_PRESS, 0, 1, false, f, m, NULL, NULL) == ZB_REMOTE_NONE,
          "an endpoint too many does nothing");
}

static void test_simple_switches(void)
{
    matter_switch_node_t st = { 0 };
    bool quiet = false;
    uint8_t notches = 0;

    /* Plain MS + MSR button (no MSM): ShortRelease emits CLICK so buttons.c can pair doubles. */
    const uint32_t f_msr = MATTER_SW_FEAT_MS | MATTER_SW_FEAT_MSR;
    check(matter_switch_decode(&st, 1, MATTER_SW_EV_INITIAL_PRESS, 0, 1, false, f_msr, 0, &quiet, &notches) == ZB_REMOTE_IGNORED,
          "MS+MSR ignores InitialPress");
    check(matter_switch_decode(&st, 1, MATTER_SW_EV_SHORT_RELEASE, 0, 2, false, f_msr, 0, &quiet, &notches) == ZB_REMOTE_CLICK,
          "MS+MSR ShortRelease emits CLICK");

    /* Bare MS button (neither MSR nor MSM): InitialPress emits CLICK. */
    check(matter_switch_decode(&st, 1, MATTER_SW_EV_INITIAL_PRESS, 0, 3, false, MATTER_SW_FEAT_MS, 0, &quiet, &notches) == ZB_REMOTE_CLICK,
          "bare MS emits CLICK on InitialPress");

    /* Latching switch (LS): SwitchLatched emits SINGLE. */
    check(matter_switch_decode(&st, 1, MATTER_SW_EV_LATCHED, 0, 4, false, MATTER_SW_FEAT_LS, 0, &quiet, &notches) == ZB_REMOTE_SINGLE,
          "LS SwitchLatched emits SINGLE");
    check(matter_switch_decode(&st, 1, MATTER_SW_EV_LATCHED, 0, 5, false, MATTER_SW_FEAT_MS, 0, &quiet, &notches) == ZB_REMOTE_NONE,
          "SwitchLatched ignored without LS feature");
}

/* An E2490 as it was read when paired: nine endpoints, three to a channel. */
static zbc_mremote_t wheel(void)
{
    zbc_mremote_t r = { .in_use = true, .id = 1, .ep_count = 9 };
    for (int i = 0; i < 9; i++) {
        const bool press = i % 3 == 2;
        r.eps[i] = (zbc_mswitch_ep_t){ .ep = (uint16_t)(i + 1), .feature_map = press ? 30 : 22,
                                       .positions = 2, .multi_press_max = press ? 3 : 18 };
    }
    return r;
}

static void test_wheel_channels(void)
{
    zbc_mremote_t r = wheel();
    check(mremote_has_channels(&r), "the E2490 has channels");
    for (uint16_t ep = 1; ep <= 9; ep++) {
        check(mremote_button_ep(&r, ep) == ep, "with the setting off every channel has its own buttons");
    }

    r.flags = ZBC_MREMOTE_FLAG_ICD | ZBC_MREMOTE_FLAG_THREAD | ZBC_MREMOTE_FLAG_ALL_CH;
    static const uint16_t want[9] = { 1, 2, 3, 1, 2, 3, 1, 2, 3 };
    for (uint16_t ep = 1; ep <= 9; ep++) {
        check(mremote_button_ep(&r, ep) == want[ep - 1], "with it on they all use the first channel's");
    }
    check(mremote_button_ep(&r, 12) == 12, "an endpoint it does not have is left alone");

    /* Where the endpoints are numbered otherwise, it is their order that counts. */
    for (int i = 0; i < 9; i++) {
        r.eps[i].ep = (uint16_t)(i + 11);
    }
    check(mremote_button_ep(&r, 11) == 11 && mremote_button_ep(&r, 15) == 12 && mremote_button_ep(&r, 19) == 13,
          "other endpoint numbers map the same way");

    /* Anything that is not three alike keeps its endpoints, whatever its flags say. */
    r = wheel();
    r.flags    = ZBC_MREMOTE_FLAG_ALL_CH;
    r.ep_count = 3;
    check(!mremote_has_channels(&r) && mremote_button_ep(&r, 3) == 3, "one channel is no channels");
    r.ep_count = 8;
    check(!mremote_has_channels(&r) && mremote_button_ep(&r, 5) == 5, "nor is a channel with an endpoint missing");
    r = wheel();
    r.flags               = ZBC_MREMOTE_FLAG_ALL_CH;
    r.eps[5].feature_map &= ~MATTER_SW_FEAT_MSL;
    check(!mremote_has_channels(&r) && mremote_button_ep(&r, 6) == 6, "nor channels that differ");

    /* Six plain buttons, and a dual button. */
    zbc_mremote_t plain = { .ep_count = 6, .flags = ZBC_MREMOTE_FLAG_ALL_CH };
    for (int i = 0; i < 6; i++) {
        plain.eps[i] = (zbc_mswitch_ep_t){ .ep = (uint16_t)(i + 1), .feature_map = 30, .multi_press_max = 2 };
    }
    check(!mremote_has_channels(&plain) && mremote_button_ep(&plain, 4) == 4, "six buttons are six buttons");
    plain.ep_count = 2;
    check(!mremote_has_channels(&plain), "the E2489 has no channels");
}

int main(void)
{
    test_wheel_channels();
    test_bilresa_dual_button();
    test_bilresa_scroll_wheel();
    test_simple_switches();
    printf("all %d checks passed\n", s_checks);
    return 0;
}
